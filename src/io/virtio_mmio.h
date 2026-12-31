#pragma once
// Private to src/io: what every virtio-mmio (version 2) device has in common:
// registers, feature negotiation, the interrupt line and split virtqueues.
//
// Not thread-safe; the owning device serializes calls. The guest is untrusted.
// Broken ring structure makes the device set DEVICE_NEEDS_RESET and stop.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <vector>
#include "vw/interfaces.h"
#include "vw/memory.h"

namespace vw {

inline constexpr uint64_t kVirtioVersion1 = 1ull << 32;
inline constexpr uint32_t kVirtioQueueMax = 256;

// Guest-physical ranges on one side (readable or writable) of a chain. Addresses
// are not checked when added, only when used.
class SegList {
public:
    void clear() { count_ = 0; total_ = 0; }
    uint64_t total() const { return total_; }

    void add(uint64_t gpa, uint64_t len) {
        if (!len) return;
        total_ += len;
        // Adjacent buffers become one, which saves file operations.
        if (count_ && segs_[count_ - 1].gpa + segs_[count_ - 1].len == gpa &&
            gpa + len > gpa)
            segs_[count_ - 1].len += len;
        else
            segs_[count_++] = {gpa, len};
    }

    // Calls fn(host pointer, length) for bytes [skip, skip+len) of the list. All
    // of it is translated before the first call, so a bad range has no effects.
    template <class Fn> bool each(GuestMemory& mem, uint64_t skip, uint64_t len, Fn fn) const {
        if (skip > total_ || len > total_ - skip) return false;
        for (int pass = 0; pass < 2; ++pass) {
            uint64_t s = skip, left = len;
            for (size_t i = 0; i < count_ && left; ++i) {
                if (s >= segs_[i].len) {
                    s -= segs_[i].len;
                    continue;
                }
                uint64_t n = std::min(segs_[i].len - s, left);
                if (segs_[i].gpa > ~0ull - s) return false;
                uint8_t* p = mem.translate(segs_[i].gpa + s, n);
                if (!p || (pass == 1 && !fn(p, n))) return false;
                s = 0;
                left -= n;
            }
        }
        return true;
    }

private:
    struct Seg { uint64_t gpa, len; };
    std::array<Seg, kVirtioQueueMax> segs_;   // a chain has at most this many descriptors
    size_t count_ = 0;
    uint64_t total_ = 0;
};

class VirtioMmio {
public:
    class Handler {
    public:
        virtual void on_notify(unsigned queue) = 0;   // only while running()
        virtual void on_reset() {}
        virtual void on_config_write(uint64_t /*off*/, uint8_t /*value*/) {}   // one byte
    protected:
        ~Handler() = default;
    };

    struct Setup {
        uint32_t device_id;
        uint64_t features;
        std::vector<uint8_t> config;   // device configuration space
        unsigned queues;
        unsigned gsi;
    };

    VirtioMmio(GuestMemory& mem, IrqLines& irq, Handler& handler, Setup setup);

    uint64_t read(uint64_t off, unsigned size);
    void write(uint64_t off, unsigned size, uint64_t value);

    // True between DRIVER_OK and the next failure or reset.
    bool running() const;

    // --- Virtqueues. All of these need running(). ---

    // Number of chains the driver has made available. Reads the index once, so a
    // caller that takes at most this many cannot be kept busy for ever. A bad
    // index fails the device and gives 0; so does a queue that is not ready.
    unsigned available(unsigned queue);
    // Takes the next chain. False (device failed) if it is malformed. The chain
    // must then be returned with complete(), or the device failed with fail().
    bool take(unsigned queue, uint16_t& head, SegList& readable, SegList& writable);
    void complete(unsigned queue, uint16_t head, uint32_t written);
    void interrupt(unsigned queue);   // after one or more complete() calls
    void fail();                      // DEVICE_NEEDS_RESET

    // For on_config_write(), which may change what the driver reads next.
    std::vector<uint8_t>& config() { return setup_.config; }

private:
    struct Queue {
        uint32_t num = 0;
        uint64_t desc = 0, avail = 0, used = 0;
        bool ready = false;
        uint16_t next_avail = 0, next_used = 0;
    };

    void write_status(uint32_t v);
    void reset();
    void set_line(bool level);
    void raise(uint32_t bits);
    void acknowledge(uint32_t bits);
    void set_ready(Queue& q, bool on);
    std::atomic_ref<uint16_t> ring16(uint64_t gpa);

    GuestMemory& mem_;
    IrqLines& irq_;
    Handler& handler_;
    Setup setup_;
    std::vector<Queue> queues_;

    uint32_t status_ = 0, device_sel_ = 0, driver_sel_ = 0, queue_sel_ = 0;
    uint64_t driver_features_ = 0;
    bool unknown_feature_ = false;
    uint32_t int_status_ = 0, unseen_ = 0;   // unseen_: raised since the last status read
    bool line_ = false;
};

}  // namespace vw
