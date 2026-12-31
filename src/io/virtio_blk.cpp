// virtio-blk: one request queue on top of virtio_mmio.h.
//
// Requests run synchronously on the vCPU thread that writes QueueNotify. One mutex
// guards everything, because any vCPU may do so. The guest is untrusted: a well-formed chain holding a bad request is
// completed with an error status. Nothing here allocates or throws after create().
#include "vw/io.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include "disk_image.h"
#include "virtio_mmio.h"
#include "vw/layout.h"

namespace vw {
namespace {

constexpr uint32_t kSegMax = 126;
constexpr uint32_t kSizeMax = 64 * 1024;
// The largest request the advertised limits allow. Also bounds the work one
// notify can cause: at most kVirtioQueueMax requests of this size.
constexpr uint64_t kMaxRequest = uint64_t(kSegMax) * kSizeMax;

constexpr uint64_t kFSizeMax = 1ull << 1, kFSegMax = 1ull << 2, kFRo = 1ull << 5,
                   kFBlkSize = 1ull << 6, kFFlush = 1ull << 9;

enum : uint32_t { kReqIn = 0, kReqOut = 1, kReqFlush = 4, kReqGetId = 8 };
enum : uint8_t { kOk = 0, kIoErr = 1, kUnsupported = 2 };

struct RequestHeader { uint32_t type, reserved; uint64_t sector; };
static_assert(sizeof(RequestHeader) == 16);

struct Config {
    uint64_t capacity;
    uint32_t size_max, seg_max, geometry, blk_size;
};
static_assert(sizeof(Config) == 24);

VirtioMmio::Setup make_setup(const DiskImage& disk) {
    const Config config{disk.size() / DiskImage::kSector, kSizeMax, kSegMax, 0,
                        uint32_t(DiskImage::kSector)};
    auto* bytes = reinterpret_cast<const uint8_t*>(&config);
    return {2, kVirtioVersion1 | kFFlush | kFSizeMax | kFSegMax | kFBlkSize | (disk.read_only() ? kFRo : 0),
            {bytes, bytes + sizeof config}, 1, layout::kGsiVirtio};
}

class Blk final : public VirtioBlk, private VirtioMmio::Handler {
public:
    Blk(GuestMemory& mem, IrqLines& irq, const std::string& path, bool read_only)
        : mem_(mem), disk_(path, read_only), capacity_(disk_.size() / DiskImage::kSector),
          virtio_(mem, irq, *this, make_setup(disk_)) {}

    void attach(Bus& bus) override {
        bus.add_mmio(layout::kVirtioBlkBase, layout::kVirtioSize, this);
    }
    uint64_t mmio_read(uint64_t off, unsigned size) override {
        std::lock_guard lock(mutex_);
        return virtio_.read(off, size);
    }
    void mmio_write(uint64_t off, unsigned size, uint64_t value) override {
        std::lock_guard lock(mutex_);
        virtio_.write(off, size, value);
    }

private:
    // available() is asked once: a request may legally write over the ring itself,
    // and asking again would let it feed this loop for ever. The driver notifies
    // again for later buffers because we never suppress that.
    void on_notify(unsigned) override {
        bool completed = false;
        for (unsigned left = virtio_.available(0); left; --left) {
            uint16_t head;
            uint32_t written = 0;
            if (!virtio_.take(0, head, readable_, writable_)) break;
            if (!execute(written)) {
                virtio_.fail();
                break;
            }
            virtio_.complete(0, head, written);
            completed = true;
        }
        if (completed) virtio_.interrupt(0);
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
        if (sector >= capacity_ || len / DiskImage::kSector > capacity_ - sector) return false;
        pos = sector * DiskImage::kSector;
        return true;
    }

    GuestMemory& mem_;
    DiskImage disk_;
    const uint64_t capacity_;
    std::mutex mutex_;
    VirtioMmio virtio_;
    SegList readable_, writable_;
};

}  // namespace

std::unique_ptr<VirtioBlk> VirtioBlk::create(GuestMemory& mem, IrqLines& irq,
                                             const std::string& path, bool read_only) {
    return std::make_unique<Blk>(mem, irq, path, read_only);
}

}  // namespace vw
