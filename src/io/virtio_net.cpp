// virtio-net: receive queue 0, transmit queue 1, no offloads.
//
// Threads: the vCPU does register access and transmits; the network thread calls
// receive(). One mutex guards everything. The guest is untrusted.
#include "vw/io.h"

#include <cstring>
#include <deque>
#include <mutex>
#include <vector>
#include "virtio_mmio.h"
#include "vw/layout.h"

namespace vw {
namespace {

constexpr unsigned kRx = 0, kTx = 1;
constexpr uint64_t kFMac = 1ull << 5;
constexpr size_t kHeader = 12;           // virtio_net_hdr with num_buffers
constexpr size_t kMinFrame = 14;         // Ethernet header
constexpr size_t kMaxFrame = 1514;       // Ethernet header and 1500 bytes
// Frames waiting for the guest to supply buffers. Beyond this they are dropped,
// as a real card does; TCP then slows down.
constexpr size_t kMaxPending = 1024;

class Net final : public VirtioNet, private VirtioMmio::Handler {
public:
    Net(GuestMemory& mem, IrqLines& irq, FrameSink& out)
        : mem_(mem), out_(out),
          virtio_(mem, irq, *this,
                  // The first byte marks a locally administered address.
                  {1, kVirtioVersion1 | kFMac, {0x52, 0x54, 0x00, 0x56, 0x57, 0x01}, 2,
                   layout::kGsiVirtioNet}) {}

    void attach(Bus& bus) override {
        bus.add_mmio(layout::kVirtioNetBase, layout::kVirtioSize, this);
    }
    uint64_t mmio_read(uint64_t off, unsigned size) override {
        std::lock_guard lock(mutex_);
        return virtio_.read(off, size);
    }
    void mmio_write(uint64_t off, unsigned size, uint64_t value) override {
        std::lock_guard lock(mutex_);
        virtio_.write(off, size, value);
    }

    void receive(const uint8_t* frame, size_t len) override {
        if (len < kMinFrame || len > kMaxFrame) return;
        std::lock_guard lock(mutex_);
        if (!virtio_.running() || pending_.size() >= kMaxPending) return;
        pending_.emplace_back(frame, frame + len);
        fill_receive_buffers();
    }

private:
    void on_reset() override { pending_.clear(); }
    void on_notify(unsigned queue) override {
        if (queue == kRx) fill_receive_buffers();
        else transmit();
    }

    void fill_receive_buffers() {
        if (pending_.empty()) return;
        bool completed = false;
        for (unsigned left = virtio_.available(kRx); left && !pending_.empty(); --left) {
            uint16_t head;
            if (!virtio_.take(kRx, head, readable_, writable_)) break;
            const std::vector<uint8_t>& frame = pending_.front();
            uint8_t packet[kHeader + kMaxFrame] = {};
            packet[10] = 1;   // num_buffers; no other header field is in use
            std::memcpy(packet + kHeader, frame.data(), frame.size());
            const uint8_t* src = packet;
            const size_t total = kHeader + frame.size();
            // The driver must supply buffers for a whole frame, in RAM.
            if (!writable_.each(mem_, 0, total, [&](uint8_t* p, uint64_t n) {
                    std::memcpy(p, src, n);
                    src += n;
                    return true;
                })) {
                virtio_.fail();
                break;
            }
            virtio_.complete(kRx, head, uint32_t(total));
            pending_.pop_front();
            completed = true;
        }
        if (completed) virtio_.interrupt(kRx);
    }

    void transmit() {
        bool completed = false;
        for (unsigned left = virtio_.available(kTx); left; --left) {
            uint16_t head;
            if (!virtio_.take(kTx, head, readable_, writable_)) break;
            // Copied once, so the guest cannot change a frame after it was checked.
            // Anything that is not a possible frame is dropped, like a bad cable would.
            uint8_t frame[kMaxFrame];
            const uint64_t len = readable_.total() < kHeader ? 0 : readable_.total() - kHeader;
            uint8_t* dst = frame;
            if (len >= kMinFrame && len <= kMaxFrame &&
                readable_.each(mem_, kHeader, len, [&](const uint8_t* p, uint64_t n) {
                    std::memcpy(dst, p, n);
                    dst += n;
                    return true;
                }))
                out_.transmit(frame, size_t(len));
            virtio_.complete(kTx, head, 0);
            completed = true;
        }
        if (completed) virtio_.interrupt(kTx);
    }

    GuestMemory& mem_;
    FrameSink& out_;
    std::mutex mutex_;
    VirtioMmio virtio_;
    SegList readable_, writable_;
    std::deque<std::vector<uint8_t>> pending_;
};

}  // namespace

std::unique_ptr<VirtioNet> VirtioNet::create(GuestMemory& mem, IrqLines& irq, FrameSink& out) {
    return std::make_unique<Net>(mem, irq, out);
}

}  // namespace vw
