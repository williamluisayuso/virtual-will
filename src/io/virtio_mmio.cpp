#include "virtio_mmio.h"

#include <cstring>
#include <utility>

namespace vw {
namespace {

enum Reg : uint64_t {
    kMagic = 0x00, kVersion = 0x04, kDeviceId = 0x08, kVendorId = 0x0C,
    kDeviceFeatures = 0x10, kDeviceFeaturesSel = 0x14,
    kDriverFeatures = 0x20, kDriverFeaturesSel = 0x24,
    kQueueSel = 0x30, kQueueNumMax = 0x34, kQueueNum = 0x38, kQueueReady = 0x44,
    kQueueNotify = 0x50, kInterruptStatus = 0x60, kInterruptAck = 0x64, kStatus = 0x70,
    kDescLow = 0x80, kDescHigh = 0x84, kAvailLow = 0x90, kAvailHigh = 0x94,
    kUsedLow = 0xA0, kUsedHigh = 0xA4, kShmFirst = 0xB0, kShmLast = 0xBC,
    kConfigGeneration = 0xFC, kConfig = 0x100,
};

enum : uint32_t {
    kAcknowledge = 1, kDriver = 2, kDriverOk = 4, kFeaturesOk = 8, kNeedsReset = 0x40, kFailed = 0x80,
    kIntRing = 1, kIntConfig = 2,
};

constexpr uint16_t kDescNext = 1, kDescWrite = 2, kDescIndirect = 4;
constexpr uint16_t kAvailNoInterrupt = 1;

struct Desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct UsedElem { uint32_t id, len; };
static_assert(sizeof(Desc) == 16 && sizeof(UsedElem) == 8);

void set_low(uint64_t& r, uint32_t v) { r = (r & ~0xFFFFFFFFull) | v; }
void set_high(uint64_t& r, uint32_t v) { r = (r & 0xFFFFFFFFull) | uint64_t(v) << 32; }

}  // namespace

VirtioMmio::VirtioMmio(GuestMemory& mem, IrqLines& irq, Handler& handler, Setup setup)
    : mem_(mem), irq_(irq), handler_(handler), setup_(std::move(setup)), queues_(setup_.queues) {}

uint64_t VirtioMmio::read(uint64_t off, unsigned size) {
    if (off >= kConfig) {   // any width; bytes past the structure read as zero
        uint64_t v = 0;
        off -= kConfig;
        if (off < setup_.config.size())
            std::memcpy(&v, setup_.config.data() + off,
                        size_t(std::min<uint64_t>({size, sizeof v, setup_.config.size() - off})));
        return v;
    }
    if (size != 4 || off % 4) return 0;   // the spec allows only aligned 32-bit
    if (off >= kShmFirst && off <= kShmLast) return 0xFFFFFFFF;   // no such region
    switch (off) {
    case kMagic: return 0x74726976;      // "virt"
    case kVersion: return 2;
    case kDeviceId: return setup_.device_id;
    case kVendorId: return 0x4C495756;   // "VWIL"
    case kDeviceFeatures:
        return device_sel_ < 2 ? uint32_t(setup_.features >> (32 * device_sel_)) : 0;
    case kQueueNumMax: return queue_sel_ < queues_.size() ? kVirtioQueueMax : 0;
    case kQueueReady: return queue_sel_ < queues_.size() && queues_[queue_sel_].ready;
    case kInterruptStatus:
        unseen_ = 0;
        return int_status_;
    case kStatus: return status_;
    case kConfigGeneration: return 0;    // it only changes in answer to a write
    default: return 0;
    }
}

void VirtioMmio::write(uint64_t off, unsigned size, uint64_t value) {
    if (off >= kConfig) {
        for (unsigned i = 0; i < size && i < 8; ++i) handler_.on_config_write(off - kConfig + i, uint8_t(value >> (8 * i)));
        return;
    }
    if (size != 4 || off % 4) return;
    uint32_t v = uint32_t(value);
    switch (off) {
    case kDeviceFeaturesSel: device_sel_ = v; return;
    case kDriverFeaturesSel: driver_sel_ = v; return;
    case kDriverFeatures:
        if (status_ & kFeaturesOk) return;   // already agreed
        if (driver_sel_ < 2) {
            unsigned shift = 32 * driver_sel_;
            driver_features_ = (driver_features_ & ~(0xFFFFFFFFull << shift)) | uint64_t(v) << shift;
        } else if (v) {
            unknown_feature_ = true;   // nothing is offered above bit 63
        }
        return;
    case kQueueSel: queue_sel_ = v; return;
    case kQueueNotify:
        if (v < queues_.size() && running()) handler_.on_notify(v);
        return;
    case kInterruptAck: acknowledge(v); return;
    case kStatus: write_status(v); return;
    }
    if (queue_sel_ >= queues_.size()) return;
    Queue& q = queues_[queue_sel_];
    if (off == kQueueReady) {
        set_ready(q, v & 1);
        return;
    }
    if (q.ready) return;   // a live queue cannot be moved
    switch (off) {
    case kQueueNum: q.num = v; break;
    case kDescLow: set_low(q.desc, v); break;
    case kDescHigh: set_high(q.desc, v); break;
    case kAvailLow: set_low(q.avail, v); break;
    case kAvailHigh: set_high(q.avail, v); break;
    case kUsedLow: set_low(q.used, v); break;
    case kUsedHigh: set_high(q.used, v); break;
    default: break;
    }
}

bool VirtioMmio::running() const {
    return (status_ & kDriverOk) && !(status_ & (kNeedsReset | kFailed));
}

// --- status and interrupts ---

void VirtioMmio::write_status(uint32_t v) {
    if (v == 0) {
        reset();
        return;
    }
    // Bits only accumulate; only a reset clears them.
    status_ |= v & (kAcknowledge | kDriver | kFailed);
    if ((v & kFeaturesOk) && (status_ & kDriver) && (driver_features_ & kVirtioVersion1) &&
        !(driver_features_ & ~setup_.features) && !unknown_feature_)
        status_ |= kFeaturesOk;
    if ((v & kDriverOk) && (status_ & kFeaturesOk)) {
        bool first = !(status_ & kDriverOk);
        status_ |= kDriverOk;
        // A failure before now could not be signalled yet.
        if (first && (status_ & kNeedsReset)) raise(kIntConfig);
    }
}

void VirtioMmio::reset() {
    status_ = device_sel_ = driver_sel_ = queue_sel_ = 0;
    driver_features_ = 0;
    unknown_feature_ = false;
    for (Queue& q : queues_) q = {};
    int_status_ = unseen_ = 0;
    set_line(false);
    handler_.on_reset();
}

void VirtioMmio::fail() {
    status_ |= kNeedsReset;
    if (status_ & kDriverOk) raise(kIntConfig);
}

void VirtioMmio::set_line(bool level) {
    if (level == line_) return;
    line_ = level;
    irq_.set_irq(setup_.gsi, level);
}

void VirtioMmio::raise(uint32_t bits) {
    int_status_ |= bits;
    unseen_ |= bits;
    set_line(true);
}

// The line is edge-triggered, so an event that arrives while it is high makes
// no edge. If one arrived since the driver last read InterruptStatus, this
// acknowledgement cannot have been meant for it: keep it pending and make a
// new edge. (A driver that never reads the status gets one extra interrupt.)
void VirtioMmio::acknowledge(uint32_t bits) {
    uint32_t missed = unseen_ & int_status_;
    int_status_ &= ~bits | missed;
    unseen_ &= ~bits;
    if (!int_status_ || missed) set_line(false);
    if (int_status_) set_line(true);
}

// --- virtqueues ---

void VirtioMmio::set_ready(Queue& q, bool on) {
    if (!on) {
        q.ready = false;
        return;
    }
    if (q.ready || !(status_ & kFeaturesOk) || (status_ & kNeedsReset)) return;
    bool ok = q.num && q.num <= kVirtioQueueMax && !(q.num & (q.num - 1)) &&
              q.desc % 16 == 0 && q.avail % 2 == 0 && q.used % 4 == 0 &&
              mem_.translate(q.desc, 16ull * q.num) &&
              mem_.translate(q.avail, 4 + 2ull * q.num) &&
              mem_.translate(q.used, 4 + 8ull * q.num);
    if (!ok) {
        fail();
        return;
    }
    q.next_avail = q.next_used = 0;
    q.ready = true;
}

// A naturally aligned ring field. set_ready() proved it is inside RAM, whose
// size never changes; translate() is still the only way to get the pointer.
std::atomic_ref<uint16_t> VirtioMmio::ring16(uint64_t gpa) {
    return std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t*>(mem_.translate(gpa, 2)));
}

unsigned VirtioMmio::available(unsigned queue) {
    Queue& q = queues_[queue];
    if (!running() || !q.ready) return 0;
    uint16_t count = uint16_t(ring16(q.avail + 2).load(std::memory_order_acquire) - q.next_avail);
    if (count <= q.num) return count;
    fail();
    return 0;
}

bool VirtioMmio::take(unsigned queue, uint16_t& head, SegList& readable, SegList& writable) {
    Queue& q = queues_[queue];
    head = ring16(q.avail + 4 + 2 * (q.next_avail % q.num)).load(std::memory_order_relaxed);
    readable.clear();
    writable.clear();
    bool seen_writable = false;
    uint32_t index = head;
    for (uint32_t n = 0; n < q.num; ++n) {   // a longer chain must be a loop
        Desc d;
        if (index >= q.num || !mem_.load(q.desc + 16ull * index, d)) break;
        if (d.flags & kDescIndirect) break;   // not offered
        bool is_writable = d.flags & kDescWrite;
        if (seen_writable && !is_writable) break;   // readable ones come first
        seen_writable = is_writable;
        (is_writable ? writable : readable).add(d.addr, d.len);
        if (!(d.flags & kDescNext)) {
            ++q.next_avail;
            return true;
        }
        index = d.next;
    }
    fail();
    return false;
}

void VirtioMmio::complete(unsigned queue, uint16_t head, uint32_t written) {
    Queue& q = queues_[queue];
    mem_.store(q.used + 4 + 8 * (q.next_used % q.num), UsedElem{head, written});
    // Release: the data and element are visible before the index.
    ring16(q.used + 2).store(++q.next_used, std::memory_order_release);
}

void VirtioMmio::interrupt(unsigned queue) {
    // Pairs with the driver's barrier between enabling interrupts and
    // re-checking the used index; without it both sides could miss the other.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (!(ring16(queues_[queue].avail).load(std::memory_order_relaxed) & kAvailNoInterrupt))
        raise(kIntRing);
}

}  // namespace vw
