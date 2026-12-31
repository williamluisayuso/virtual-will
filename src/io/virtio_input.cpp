// virtio-input: a keyboard, or a tablet with mouse buttons and a wheel.
//
// Threads: the vCPU does register access, the window calls send(). One mutex
// guards everything. The guest is untrusted.
#include "vw/io.h"

#include <cstring>
#include <deque>
#include <mutex>
#include <string_view>
#include <vector>
#include "virtio_mmio.h"
#include "vw/evdev.h"
#include "vw/layout.h"

namespace vw {
namespace {

using namespace evdev;

constexpr unsigned kEvents = 0, kStatus = 1;
constexpr size_t kPayload = 8, kConfigSize = 136;   // select, subsel, size, 5 unused, 128 of data
constexpr size_t kMaxPending = 4096;
enum : uint8_t { kName = 1, kIds = 3, kEventBits = 0x11, kAbsInfo = 0x12 };   // select

static_assert(sizeof(InputEvent) == 8);   // the wire format

class Input final : public VirtioInput, private VirtioMmio::Handler {
public:
    Input(GuestMemory& mem, IrqLines& irq, Kind kind)
        : mem_(mem), keyboard_(kind == Kind::Keyboard),
          virtio_(mem, irq, *this,
                  {18, kVirtioVersion1, std::vector<uint8_t>(kConfigSize), 2,
                   keyboard_ ? layout::kGsiKeyboard : layout::kGsiTablet}) {}

    void attach(Bus& bus) override {
        bus.add_mmio(keyboard_ ? layout::kKeyboardBase : layout::kTabletBase, layout::kVirtioSize, this);
    }
    uint64_t mmio_read(uint64_t off, unsigned size) override {
        std::lock_guard lock(mutex_);
        return virtio_.read(off, size);
    }
    void mmio_write(uint64_t off, unsigned size, uint64_t value) override {
        std::lock_guard lock(mutex_);
        virtio_.write(off, size, value);
    }

    void send(const InputEvent* events, size_t count) override {
        std::lock_guard lock(mutex_);
        if (!virtio_.running() || !count) return;
        // Only the latest position matters if the guest is behind.
        const bool move = is_move(events, count);
        if (move && last_is_move_ && pending_.size() >= count + 1)
            pending_.resize(pending_.size() - (count + 1));
        if (pending_.size() + count + 1 > kMaxPending) return;
        pending_.insert(pending_.end(), events, events + count);
        pending_.push_back({kSyn, 0, 0});
        last_is_move_ = move;
        deliver();
    }

private:
    static bool is_move(const InputEvent* e, size_t n) {
        return n == 2 && e[0].type == kAbs && e[1].type == kAbs;
    }

    void on_reset() override {
        pending_.clear();
        last_is_move_ = false;
        std::fill(virtio_.config().begin(), virtio_.config().end(), uint8_t(0));
    }
    void on_notify(unsigned queue) override {
        if (queue == kEvents) return deliver();
        // Keyboard lights, which nobody shows.
        const unsigned count = virtio_.available(kStatus);
        for (unsigned i = 0; i < count; ++i) {
            uint16_t head;
            if (!virtio_.take(kStatus, head, readable_, writable_)) return;
            virtio_.complete(kStatus, head, 0);
        }
        if (count) virtio_.interrupt(kStatus);
    }

    void deliver() {
        bool completed = false;
        for (unsigned left = pending_.empty() ? 0 : virtio_.available(kEvents); left && !pending_.empty(); --left) {
            uint16_t head;
            if (!virtio_.take(kEvents, head, readable_, writable_)) return;
            const uint8_t* src = reinterpret_cast<const uint8_t*>(&pending_.front());
            if (!writable_.each(mem_, 0, sizeof(InputEvent), [&](uint8_t* p, uint64_t n) {
                    std::memcpy(p, src, n);
                    src += n;
                    return true;
                }))
                return virtio_.fail();
            virtio_.complete(kEvents, head, sizeof(InputEvent));
            pending_.pop_front();
            last_is_move_ = false;   // a report that is partly delivered must stay whole
            completed = true;
        }
        if (completed) virtio_.interrupt(kEvents);
    }

    // The driver writes select and subsel, then reads size and data.
    void on_config_write(uint64_t off, uint8_t value) override {
        if (off > 1) return;
        std::vector<uint8_t>& c = virtio_.config();
        c[size_t(off)] = value;
        std::fill(c.begin() + 2, c.end(), uint8_t(0));
        std::vector<uint8_t> data = describe(c[0], c[1]);
        c[2] = uint8_t(data.size());
        std::copy(data.begin(), data.end(), c.begin() + kPayload);
    }

    std::vector<uint8_t> describe(uint8_t select, uint8_t sub) const {
        std::vector<uint8_t> d;
        auto bits = [&d](unsigned first, unsigned last) {
            if (d.size() <= last / 8) d.resize(last / 8 + 1);
            for (unsigned b = first; b <= last; ++b) d[b / 8] |= uint8_t(1 << b % 8);
        };
        auto le = [&d](uint32_t v, int bytes) { while (bytes--) d.push_back(uint8_t(v)), v >>= 8; };
        switch (select) {
        case kName: {
            const std::string_view name = keyboard_ ? "Virtual Will Keyboard" : "Virtual Will Tablet";
            d.assign(name.begin(), name.end());
            break;
        }
        case kIds: le(6, 2); le(0x5657, 2); le(keyboard_ ? 1 : 2, 2); le(1, 2); break;   // bus: virtual
        case kEventBits:
            if (keyboard_) {
                if (sub == kKey) bits(1, kLastKey);
                if (sub == kLed) bits(0, 2);
                if (sub == kRep) bits(0, 1);   // Linux repeats held keys itself
            } else {
                if (sub == kKey) bits(kButtonLeft, kButtonExtra);
                if (sub == kRel) bits(kRelHWheel, kRelHWheel), bits(kRelWheel, kRelWheel);
                if (sub == kAbs) bits(kAbsX, kAbsY);
            }
            break;
        case kAbsInfo:
            if (!keyboard_ && sub <= kAbsY) le(0, 4), le(uint32_t(kAbsMax), 4), le(0, 4), le(0, 4), le(0, 4);
            break;
        }
        return d;
    }

    GuestMemory& mem_;
    const bool keyboard_;
    std::mutex mutex_;
    VirtioMmio virtio_;
    SegList readable_, writable_;
    std::deque<InputEvent> pending_;
    bool last_is_move_ = false;   // the last report in pending_ is whole and only a movement
};

}  // namespace

std::unique_ptr<VirtioInput> VirtioInput::create(GuestMemory& mem, IrqLines& irq, Kind kind) {
    return std::make_unique<Input>(mem, irq, kind);
}

}  // namespace vw
