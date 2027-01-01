// virtio-snd: one output stream, 16-bit stereo at 48 kHz. No microphone, on purpose:
// the guest can play sound but never listen.
//
// Threads: the vCPUs do register access, the speaker calls pull(). One mutex guards
// everything. The guest is untrusted.
#include "vw/io.h"

#include <algorithm>
#include <cstring>
#include <deque>
#include <mutex>
#include <vector>
#include "virtio_mmio.h"
#include "vw/layout.h"

namespace vw {
namespace {

constexpr unsigned kControl = 0, kEvent = 1, kTx = 2, kRx = 3;
constexpr uint32_t kFrameBytes = 2 * kSoundChannels;
constexpr uint32_t kMaxBuffer = 1 << 20;   // bytes the guest may have waiting, over 5 s

enum : uint32_t {
    kJackInfo = 1, kPcmInfo = 0x100, kSetParams, kPrepare, kRelease, kStart, kStop, kChmapInfo = 0x200,
    kOk = 0x8000, kBadMessage, kNotSupported, kIoError,
};
constexpr uint8_t kFormatS16 = 5, kRate48000 = 7;

struct Query { uint32_t code, start, count, size; };
struct PcmInfo {
    uint32_t node, features;
    uint64_t formats, rates;
    uint8_t direction, channels_min, channels_max, padding[5];   // direction 0: output
};
struct Params {
    uint32_t code, stream, buffer_bytes, period_bytes, features;
    uint8_t channels, format, rate, padding;
};
struct Status { uint32_t status, latency_bytes; };
static_assert(sizeof(Query) == 16 && sizeof(PcmInfo) == 32 && sizeof(Params) == 24 && sizeof(Status) == 8);
static_assert(kSoundRate == 48000 && kSoundChannels == 2);

class Snd final : public VirtioSnd, private VirtioMmio::Handler {
public:
    Snd(GuestMemory& mem, IrqLines& irq, SoundOut& out)
        : mem_(mem), out_(out),
          // Configuration: no jacks, one stream, no channel maps.
          virtio_(mem, irq, *this, {25, kVirtioVersion1, {0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0}, 4, layout::kGsiSound}) {}

    void attach(Bus& bus) override { bus.add_mmio(layout::kSoundBase, layout::kVirtioSize, this); }
    uint64_t mmio_read(uint64_t off, unsigned size) override {
        std::lock_guard lock(mutex_);
        return virtio_.read(off, size);
    }
    void mmio_write(uint64_t off, unsigned size, uint64_t value) override {
        std::lock_guard lock(mutex_);
        virtio_.write(off, size, value);
    }

    bool pull(int16_t* out, size_t frames, size_t queued) override {
        std::lock_guard lock(mutex_);
        uint8_t* to = reinterpret_cast<uint8_t*>(out);
        size_t left = frames * kFrameBytes;
        if (starting_) control();   // also what came after the start
        const bool playing = state_ == State::Running && virtio_.running();
        bool completed = false;
        while (playing && left && !waiting_.empty()) {
            Buffer& b = waiting_.front();
            const size_t n = std::min(left, b.data.size() - b.played);
            std::memcpy(to, b.data.data() + b.played, n);
            b.played += n, to += n, left -= n;
            if (b.played < b.data.size()) break;
            if (!finish_front(uint32_t((queued + frames) * kFrameBytes))) break;
            completed = true;
        }
        std::memset(to, 0, left);
        if (completed && virtio_.running()) virtio_.interrupt(kTx);
        return playing;
    }

private:
    enum class State { Idle, Ready, Prepared, Running, Stopped };   // Ready: has parameters
    struct Buffer {
        uint16_t head;
        std::vector<uint8_t> data;
        size_t played;
        SegList status;
    };

    void on_reset() override {
        waiting_.clear();
        waiting_bytes_ = 0;
        state_ = State::Idle;
        starting_ = false;
    }
    void on_notify(unsigned queue) override {
        if (queue == kControl) control();
        else if (queue == kTx) accept();
        else if (queue == kRx) refuse();
        // kEvent: buffers for news, of which there never is any.
    }

    bool write_status(const SegList& to, uint32_t status, uint32_t latency = 0) {
        return put(to, Status{status, latency});
    }
    template <class T> bool put(const SegList& to, const T& value) { return put(to, &value, sizeof value); }
    bool put(const SegList& to, const void* data, size_t size) {
        const uint8_t* src = static_cast<const uint8_t*>(data);
        return to.each(mem_, 0, size, [&](uint8_t* p, uint64_t n) {
            std::memcpy(p, src, n);
            src += n;
            return true;
        });
    }
    bool get(uint64_t skip, uint8_t* to, uint64_t size) {
        return readable_.each(mem_, skip, size, [&](const uint8_t* p, uint64_t n) {
            std::memcpy(to, p, n);
            to += n;
            return true;
        });
    }

    // --- sound data: le32 stream, then samples; the answer is a Status ---

    void accept() {
        bool refused = false;
        for (unsigned left = virtio_.available(kTx); left; --left) {
            uint16_t head;
            if (!virtio_.take(kTx, head, readable_, writable_)) return;
            uint32_t stream;
            if (readable_.total() < sizeof stream || writable_.total() < sizeof(Status) ||
                !get(0, reinterpret_cast<uint8_t*>(&stream), sizeof stream))
                return virtio_.fail();
            const uint64_t size = readable_.total() - sizeof stream;
            if (stream || !size || size % kFrameBytes || size > kMaxBuffer - waiting_bytes_ ||
                state_ == State::Idle || state_ == State::Ready) {
                if (!write_status(writable_, kIoError)) return virtio_.fail();
                virtio_.complete(kTx, head, sizeof(Status));
                refused = true;
                continue;
            }
            Buffer b{head, std::vector<uint8_t>(size_t(size)), 0, writable_};
            if (!get(sizeof stream, b.data.data(), size)) return virtio_.fail();
            waiting_.push_back(std::move(b));
            waiting_bytes_ += uint32_t(size);
        }
        if (refused) virtio_.interrupt(kTx);
    }

    bool finish_front(uint32_t latency) {
        const Buffer& b = waiting_.front();
        const bool ok = write_status(b.status, kOk, latency);
        if (ok) virtio_.complete(kTx, b.head, sizeof(Status));
        else virtio_.fail();
        waiting_bytes_ -= uint32_t(b.data.size());
        waiting_.pop_front();
        return ok;
    }

    void refuse() {   // recording
        bool completed = false;
        for (unsigned left = virtio_.available(kRx); left; --left) {
            uint16_t head;
            if (!virtio_.take(kRx, head, readable_, writable_)) return;
            const uint64_t at = writable_.total();
            if (at < sizeof(Status)) return virtio_.fail();
            // The status comes after the room for samples.
            const Status s{kIoError, 0};
            const uint8_t* src = reinterpret_cast<const uint8_t*>(&s);
            if (!writable_.each(mem_, at - sizeof s, sizeof s, [&](uint8_t* p, uint64_t n) {
                    std::memcpy(p, src, n);
                    src += n;
                    return true;
                }))
                return virtio_.fail();
            virtio_.complete(kRx, head, 0);
            completed = true;
        }
        if (completed) virtio_.interrupt(kRx);
    }

    // --- control requests ---

    // A start is answered once the speaker is ready. If Linux thought that it plays
    // already, it would report an error when nothing happens for 0.2 s.
    void answer_start() {
        if (!starting_) return;
        starting_ = false;
        if (!virtio_.running()) return;
        const uint32_t ok = kOk;
        if (!put(start_reply_, ok)) return virtio_.fail();
        virtio_.complete(kControl, start_head_, sizeof ok);
        virtio_.interrupt(kControl);
    }

    void control() {
        answer_start();
        bool completed = false;
        for (unsigned left = virtio_.available(kControl); left; --left) {
            uint16_t head;
            if (!virtio_.take(kControl, head, readable_, writable_)) return;
            uint8_t raw[sizeof(Params)] = {};
            const size_t size = size_t(std::min<uint64_t>(readable_.total(), sizeof raw));
            if (size < 4 || !get(0, raw, size)) return virtio_.fail();
            PcmInfo info{};
            size_t length = sizeof(uint32_t);
            uint32_t status = answer(raw, size, info, length);
            if (writable_.total() < length) status = kBadMessage, length = sizeof status;
            uint32_t code;
            std::memcpy(&code, raw, sizeof code);
            if (code == kStart && status == kOk) {
                starting_ = true;
                start_head_ = head;
                start_reply_ = writable_;
                out_.wake();
                break;       // the rest follows after the answer
            }
            uint8_t reply[sizeof status + sizeof info];
            std::memcpy(reply, &status, sizeof status);
            std::memcpy(reply + sizeof status, &info, sizeof info);
            if (!put(writable_, reply, length)) return virtio_.fail();
            if (!virtio_.running()) return;
            virtio_.complete(kControl, head, uint32_t(length));
            completed = true;
        }
        if (completed) virtio_.interrupt(kControl);
    }

    uint32_t answer(const uint8_t* raw, size_t size, PcmInfo& info, size_t& length) {
        Query q;
        Params p;
        std::memcpy(&q, raw, sizeof q);
        std::memcpy(&p, raw, sizeof p);   // raw is zero beyond size
        if (q.code == kPcmInfo) {
            if (size < sizeof q || q.start != 0 || q.count != 1 || q.size != sizeof info) return kBadMessage;
            info.formats = 1ull << kFormatS16;
            info.rates = 1ull << kRate48000;
            info.channels_min = info.channels_max = kSoundChannels;
            length += sizeof info;
            return kOk;
        }
        if (q.code < kSetParams || q.code > kStop) return kNotSupported;
        if (size < 8 || p.stream != 0) return kBadMessage;
        switch (q.code) {
        case kSetParams:
            if (size < sizeof p || !p.period_bytes || p.period_bytes % kFrameBytes || p.buffer_bytes % p.period_bytes ||
                !p.buffer_bytes || p.buffer_bytes > kMaxBuffer)
                return kBadMessage;
            if (p.features || p.channels != kSoundChannels || p.format != kFormatS16 || p.rate != kRate48000)
                return kNotSupported;
            if (state_ == State::Running || state_ == State::Stopped) return kIoError;
            state_ = State::Ready;
            return flush();
        case kPrepare:
            if (state_ != State::Ready && state_ != State::Prepared) return kIoError;
            state_ = State::Prepared;
            return kOk;
        case kStart:
            if (state_ != State::Prepared && state_ != State::Stopped) return kIoError;
            state_ = State::Running;
            return kOk;
        case kStop:
            if (state_ != State::Running) return kIoError;
            state_ = State::Stopped;
            return kOk;
        default:   // kRelease
            if (state_ != State::Prepared && state_ != State::Stopped) return kIoError;
            state_ = State::Ready;   // the parameters stay valid
            return flush();
        }
    }

    // All sound data must be returned before a release is answered.
    uint32_t flush() {
        const bool any = !waiting_.empty();
        while (!waiting_.empty())
            if (!finish_front(0)) return kIoError;
        if (any) virtio_.interrupt(kTx);
        return kOk;
    }

    GuestMemory& mem_;
    SoundOut& out_;
    std::mutex mutex_;
    VirtioMmio virtio_;
    SegList readable_, writable_;
    State state_ = State::Idle;
    std::deque<Buffer> waiting_;
    uint32_t waiting_bytes_ = 0;
    bool starting_ = false;          // the start request start_head_ is not answered yet
    uint16_t start_head_ = 0;
    SegList start_reply_;
};

}  // namespace

std::unique_ptr<VirtioSnd> VirtioSnd::create(GuestMemory& mem, IrqLines& irq, SoundOut& out) {
    return std::make_unique<Snd>(mem, irq, out);
}

}  // namespace vw
