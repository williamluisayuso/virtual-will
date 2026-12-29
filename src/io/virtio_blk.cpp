// virtio-blk over virtio-mmio version 2, one split virtqueue.
//
// Everything runs on the vCPU thread, synchronously on QueueNotify, so there is
// no locking. The guest is untrusted. Broken ring structure makes the device set
// DEVICE_NEEDS_RESET and stop; a well-formed chain holding a bad request is
// completed with an error status. Nothing here allocates or throws after create().
#include "vw/io.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include "disk_image.h"
#include "vw/layout.h"

namespace vw {
namespace {

constexpr uint32_t kQueueMax = 256;
constexpr uint32_t kSegMax = 126;
constexpr uint32_t kSizeMax = 64 * 1024;
// The largest request the advertised limits allow. Also bounds the work one
// notify can cause: at most kQueueMax requests of this size.
constexpr uint64_t kMaxRequest = uint64_t(kSegMax) * kSizeMax;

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

constexpr uint64_t kFSizeMax = 1ull << 1, kFSegMax = 1ull << 2, kFRo = 1ull << 5,
                   kFBlkSize = 1ull << 6, kFFlush = 1ull << 9, kFVersion1 = 1ull << 32;

constexpr uint16_t kDescNext = 1, kDescWrite = 2, kDescIndirect = 4;
constexpr uint16_t kAvailNoInterrupt = 1;

enum : uint32_t { kReqIn = 0, kReqOut = 1, kReqFlush = 4, kReqGetId = 8 };
enum : uint8_t { kOk = 0, kIoErr = 1, kUnsupported = 2 };

struct Desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct UsedElem { uint32_t id, len; };
struct RequestHeader { uint32_t type, reserved; uint64_t sector; };
static_assert(sizeof(Desc) == 16 && sizeof(UsedElem) == 8 && sizeof(RequestHeader) == 16);

struct Config {
    uint64_t capacity;
    uint32_t size_max, seg_max, geometry, blk_size;
};
static_assert(sizeof(Config) == 24);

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
    std::array<Seg, kQueueMax> segs_;   // a chain has at most kQueueMax descriptors
    size_t count_ = 0;
    uint64_t total_ = 0;
};

class Blk final : public VirtioBlk {
public:
    Blk(GuestMemory& mem, IrqLines& irq, const std::string& path, bool read_only)
        : mem_(mem), irq_(irq), disk_(path, read_only) {
        features_ = kFVersion1 | kFFlush | kFSizeMax | kFSegMax | kFBlkSize | (read_only ? kFRo : 0);
        config_ = {disk_.size() / DiskImage::kSector, kSizeMax, kSegMax, 0,
                   uint32_t(DiskImage::kSector)};
    }

    void attach(Bus& bus) override {
        bus.add_mmio(layout::kVirtioBlkBase, layout::kVirtioSize, this);
    }

    uint64_t mmio_read(uint64_t off, unsigned size) override {
        if (off >= kConfig) {   // any width; bytes past the structure read as zero
            uint64_t v = 0;
            off -= kConfig;
            if (off < sizeof config_)
                std::memcpy(&v, reinterpret_cast<const uint8_t*>(&config_) + off,
                            size_t(std::min<uint64_t>({size, sizeof v, sizeof config_ - off})));
            return v;
        }
        if (size != 4 || off % 4) return 0;   // the spec allows only aligned 32-bit
        if (off >= kShmFirst && off <= kShmLast) return 0xFFFFFFFF;   // no such region
        switch (off) {
        case kMagic: return 0x74726976;      // "virt"
        case kVersion: return 2;
        case kDeviceId: return 2;            // block
        case kVendorId: return 0x4C495756;   // "VWIL"
        case kDeviceFeatures:
            return device_sel_ < 2 ? uint32_t(features_ >> (32 * device_sel_)) : 0;
        case kQueueNumMax: return queue_sel_ == 0 ? kQueueMax : 0;
        case kQueueReady: return queue_sel_ == 0 && ready_;
        case kInterruptStatus:
            unseen_ = 0;
            return int_status_;
        case kStatus: return status_;
        case kConfigGeneration: return 0;    // the configuration never changes
        default: return 0;
        }
    }

    void mmio_write(uint64_t off, unsigned size, uint64_t value) override {
        if (size != 4 || off % 4 || off >= kConfig) return;   // config is read-only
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
            if (v == 0) process_queue();
            return;
        case kInterruptAck: acknowledge(v); return;
        case kStatus: write_status(v); return;
        }
        if (queue_sel_ != 0) return;
        if (off == kQueueReady) {
            set_ready(v & 1);
            return;
        }
        if (ready_) return;   // a live queue cannot be moved
        switch (off) {
        case kQueueNum: num_ = v; break;
        case kDescLow: set_low(desc_, v); break;
        case kDescHigh: set_high(desc_, v); break;
        case kAvailLow: set_low(avail_, v); break;
        case kAvailHigh: set_high(avail_, v); break;
        case kUsedLow: set_low(used_, v); break;
        case kUsedHigh: set_high(used_, v); break;
        default: break;
        }
    }

private:
    static void set_low(uint64_t& r, uint32_t v) { r = (r & ~0xFFFFFFFFull) | v; }
    static void set_high(uint64_t& r, uint32_t v) { r = (r & 0xFFFFFFFFull) | uint64_t(v) << 32; }

    // --- status and interrupts ---

    void write_status(uint32_t v) {
        if (v == 0) {
            reset();
            return;
        }
        // Bits only accumulate; only a reset clears them.
        status_ |= v & (kAcknowledge | kDriver | kFailed);
        if ((v & kFeaturesOk) && (status_ & kDriver) && (driver_features_ & kFVersion1) &&
            !(driver_features_ & ~features_) && !unknown_feature_)
            status_ |= kFeaturesOk;
        if ((v & kDriverOk) && (status_ & kFeaturesOk)) {
            bool first = !(status_ & kDriverOk);
            status_ |= kDriverOk;
            // A failure before now could not be signalled yet.
            if (first && (status_ & kNeedsReset)) raise(kIntConfig);
        }
    }

    void reset() {
        status_ = device_sel_ = driver_sel_ = queue_sel_ = num_ = 0;
        driver_features_ = desc_ = avail_ = used_ = 0;
        unknown_feature_ = ready_ = false;
        next_avail_ = next_used_ = 0;
        int_status_ = unseen_ = 0;
        set_line(false);
    }

    void fail() {
        status_ |= kNeedsReset;
        if (status_ & kDriverOk) raise(kIntConfig);
    }

    void set_line(bool level) {
        if (level == line_) return;
        line_ = level;
        irq_.set_irq(layout::kGsiVirtio, level);
    }

    void raise(uint32_t bits) {
        int_status_ |= bits;
        unseen_ |= bits;
        set_line(true);
    }

    // The line is edge-triggered, so an event that arrives while it is high makes
    // no edge. If one arrived since the driver last read InterruptStatus, this
    // acknowledgement cannot have been meant for it: keep it pending and make a
    // new edge. (A driver that never reads the status gets one extra interrupt.)
    void acknowledge(uint32_t bits) {
        uint32_t missed = unseen_ & int_status_;
        int_status_ &= ~bits | missed;
        unseen_ &= ~bits;
        if (!int_status_ || missed) set_line(false);
        if (int_status_) set_line(true);
    }

    // --- virtqueue ---

    void set_ready(bool on) {
        if (!on) {
            ready_ = false;
            return;
        }
        if (ready_ || !(status_ & kFeaturesOk) || (status_ & kNeedsReset)) return;
        bool ok = num_ && num_ <= kQueueMax && !(num_ & (num_ - 1)) &&
                  desc_ % 16 == 0 && avail_ % 2 == 0 && used_ % 4 == 0 &&
                  mem_.translate(desc_, 16ull * num_) &&
                  mem_.translate(avail_, 4 + 2ull * num_) &&
                  mem_.translate(used_, 4 + 8ull * num_);
        if (!ok) {
            fail();
            return;
        }
        next_avail_ = next_used_ = 0;
        ready_ = true;
    }

    // A naturally aligned ring field. set_ready() proved it is inside RAM, whose
    // size never changes; translate() is still the only way to get the pointer.
    std::atomic_ref<uint16_t> ring16(uint64_t gpa) {
        return std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t*>(mem_.translate(gpa, 2)));
    }

    void process_queue() {
        if (!ready_ || !(status_ & kDriverOk) || (status_ & (kNeedsReset | kFailed))) return;
        // Read the index once: a request may legally write over the ring itself,
        // and re-reading would let it feed this loop for ever. The driver
        // notifies again for later buffers because we never suppress that.
        uint16_t end = ring16(avail_ + 2).load(std::memory_order_acquire);
        if (uint16_t(end - next_avail_) > num_) {
            fail();
            return;
        }
        bool completed = false;
        while (next_avail_ != end) {
            uint16_t head = ring16(avail_ + 4 + 2 * (next_avail_ % num_)).load(std::memory_order_relaxed);
            uint32_t written = 0;
            if (!read_chain(head) || !execute(written)) {
                fail();
                break;
            }
            ++next_avail_;
            mem_.store(used_ + 4 + 8 * (next_used_ % num_), UsedElem{head, written});
            // Release: the data, status and element are visible before the index.
            ring16(used_ + 2).store(++next_used_, std::memory_order_release);
            completed = true;
        }
        if (!completed) return;
        // Pairs with the driver's barrier between enabling interrupts and
        // re-checking the used index; without it both sides could miss the other.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!(ring16(avail_).load(std::memory_order_relaxed) & kAvailNoInterrupt)) raise(kIntRing);
    }

    // Collects a chain into readable_ / writable_. False if it is malformed.
    bool read_chain(uint32_t index) {
        readable_.clear();
        writable_.clear();
        bool seen_writable = false;
        for (uint32_t n = 0; n < num_; ++n) {   // a longer chain must be a loop
            Desc d;
            if (index >= num_ || !mem_.load(desc_ + 16ull * index, d)) return false;
            if (d.flags & kDescIndirect) return false;   // not offered
            bool writable = d.flags & kDescWrite;
            if (seen_writable && !writable) return false;   // readable ones come first
            seen_writable = writable;
            (writable ? writable_ : readable_).add(d.addr, d.len);
            if (!(d.flags & kDescNext)) return true;
            index = d.next;
        }
        return false;
    }

    // Runs the collected request. False only if there is nowhere to put a status.
    bool execute(uint32_t& written) {
        if (!writable_.total()) return false;
        uint64_t in_len = writable_.total() - 1;   // the last writable byte is the status
        uint8_t* status = nullptr;
        if (!writable_.each(mem_, in_len, 1, [&](uint8_t* p, uint64_t) { status = p; return true; }))
            return false;
        uint32_t data = 0;
        uint8_t result = run_request(in_len, data);
        *status = result;
        written = data + 1;
        return true;
    }

    uint8_t run_request(uint64_t in_len, uint32_t& data) {
        RequestHeader h{};
        auto* dst = reinterpret_cast<uint8_t*>(&h);   // the header may be split up
        if (!readable_.each(mem_, 0, sizeof h, [&](const uint8_t* p, uint64_t n) {
                std::memcpy(dst, p, n);
                dst += n;
                return true;
            }))
            return kIoErr;
        uint64_t out_len = readable_.total() - sizeof h;

        switch (h.type) {
        case kReqIn: {
            uint64_t pos;
            if (out_len || !check_range(h.sector, in_len, pos)) return kIoErr;
            if (!writable_.each(mem_, 0, in_len, [&](uint8_t* p, uint64_t n) {
                    bool ok = disk_.read(pos, p, n);
                    pos += n;
                    return ok;
                }))
                return kIoErr;
            data = uint32_t(in_len);
            return kOk;
        }
        case kReqOut: {
            uint64_t pos;
            if (disk_.read_only() || in_len || !check_range(h.sector, out_len, pos)) return kIoErr;
            return readable_.each(mem_, sizeof h, out_len, [&](const uint8_t* p, uint64_t n) {
                bool ok = disk_.write(pos, p, n);
                pos += n;
                return ok;
            }) ? kOk : kIoErr;
        }
        case kReqFlush:
            return disk_.flush() ? kOk : kIoErr;
        case kReqGetId: {
            static constexpr char kId[20] = "virtual-will-disk0";
            uint64_t n = std::min<uint64_t>(in_len, sizeof kId);
            const char* src = kId;
            if (!n || !writable_.each(mem_, 0, n, [&](uint8_t* p, uint64_t len) {
                    std::memcpy(p, src, len);
                    src += len;
                    return true;
                }))
                return kIoErr;
            data = uint32_t(n);
            return kOk;
        }
        default:
            return kUnsupported;
        }
    }

    // Written so that no guest value can overflow.
    bool check_range(uint64_t sector, uint64_t len, uint64_t& pos) const {
        if (!len || len > kMaxRequest || len % DiskImage::kSector) return false;
        if (sector >= config_.capacity || len / DiskImage::kSector > config_.capacity - sector) return false;
        pos = sector * DiskImage::kSector;
        return true;
    }

    GuestMemory& mem_;
    IrqLines& irq_;
    DiskImage disk_;
    uint64_t features_;
    Config config_;

    uint32_t status_ = 0, device_sel_ = 0, driver_sel_ = 0, queue_sel_ = 0;
    uint64_t driver_features_ = 0;
    bool unknown_feature_ = false;
    uint32_t int_status_ = 0, unseen_ = 0;   // unseen_: raised since the last status read
    bool line_ = false;

    uint32_t num_ = 0;
    uint64_t desc_ = 0, avail_ = 0, used_ = 0;
    bool ready_ = false;
    uint16_t next_avail_ = 0, next_used_ = 0;
    SegList readable_, writable_;
};

}  // namespace

std::unique_ptr<VirtioBlk> VirtioBlk::create(GuestMemory& mem, IrqLines& irq,
                                             const std::string& path, bool read_only) {
    return std::make_unique<Blk>(mem, irq, path, read_only);
}

}  // namespace vw
