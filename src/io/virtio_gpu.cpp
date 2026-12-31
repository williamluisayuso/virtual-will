// virtio-gpu, 2D only: one screen and a hardware pointer.
//
// The guest makes images ("resources"), copies pixels from its memory into them
// and shows one. Commands run at once, on the vCPU thread. The guest is untrusted:
// a bad command gets an error answer, broken ring structure fails the device.
#include "vw/io.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <vector>
#include "virtio_mmio.h"
#include "vw/layout.h"

namespace vw {
namespace {

constexpr unsigned kControl = 0;   // the other queue is for the pointer
constexpr uint32_t kFence = 1;
constexpr uint32_t kMaxSide = 4096;
constexpr uint64_t kMaxPixels = 32u << 20;   // in all resources together: 128 MiB
constexpr size_t kMaxResources = 1024;
constexpr uint32_t kPointerSide = 64;

enum : uint32_t {
    kGetDisplayInfo = 0x100, kCreate2d, kUnref, kSetScanout, kFlush, kTransfer, kAttach, kDetach,
    kUpdateCursor = 0x300, kMoveCursor,
    kOk = 0x1100, kOkDisplayInfo,
    kErrUnspecified = 0x1200, kErrMemory, kErrScanout, kErrResource, kErrContext, kErrParameter,
};

struct Header { uint32_t type, flags; uint64_t fence; uint32_t context; uint8_t ring, pad[3]; };
struct Rect { uint32_t x, y, w, h; };
struct Create2d { uint32_t id, format, w, h; };
struct SetScanout { Rect rect; uint32_t scanout, id; };
struct Flush { Rect rect; uint32_t id, pad; };
struct Transfer { Rect rect; uint64_t offset; uint32_t id, pad; };
struct Attach { uint32_t id, count; };
struct Entry { uint64_t gpa; uint32_t len, pad; };
struct Cursor { uint32_t scanout, x, y, pad; uint32_t id, hot_x, hot_y, pad2; };
struct DisplayInfo { struct { Rect rect; uint32_t enabled, flags; } screens[16]; };
static_assert(sizeof(Header) == 24 && sizeof(Transfer) == 32 && sizeof(DisplayInfo) == 384);

bool inside(const Rect& r, uint32_t w, uint32_t h) {
    return r.x <= w && r.w <= w - r.x && r.y <= h && r.h <= h - r.y;
}

struct Resource {
    struct Piece { uint64_t start, gpa, len; };   // start: position in the backing
    uint32_t w = 0, h = 0;
    std::vector<uint32_t> pixels;
    std::vector<Piece> backing;
    uint64_t backing_size = 0;
};

class Gpu final : public VirtioGpu, private VirtioMmio::Handler {
public:
    Gpu(GuestMemory& mem, IrqLines& irq, Screen& screen)
        : mem_(mem), screen_(screen),
          // Configuration: two event words, the number of screens, no 3D.
          virtio_(mem, irq, *this, {16, kVirtioVersion1, {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0}, 2,
                                    layout::kGsiVirtioGpu}) {}

    void attach(Bus& bus) override { bus.add_mmio(layout::kVirtioGpuBase, layout::kVirtioSize, this); }
    uint64_t mmio_read(uint64_t off, unsigned size) override {
        std::lock_guard lock(mutex_);
        return virtio_.read(off, size);
    }
    void mmio_write(uint64_t off, unsigned size, uint64_t value) override {
        std::lock_guard lock(mutex_);
        virtio_.write(off, size, value);
    }

private:
    void on_reset() override {
        resources_.clear();
        used_pixels_ = 0;
        show(0, {});
    }

    void on_notify(unsigned queue) override {
        bool completed = false;
        for (unsigned left = virtio_.available(queue); left; --left) {
            uint16_t head;
            if (!virtio_.take(queue, head, in_, out_)) break;
            virtio_.complete(queue, head, handle(queue));
            completed = true;
        }
        if (completed) virtio_.interrupt(queue);
    }

    bool read(uint64_t at, void* dst, uint64_t len) {
        auto* d = static_cast<uint8_t*>(dst);
        return in_.each(mem_, at, len, [&](const uint8_t* p, uint64_t n) {
            std::memcpy(d, p, n);
            d += n;
            return true;
        });
    }
    template <class T> bool body(T& t) { return read(sizeof(Header), &t, sizeof t); }

    // Returns the number of bytes answered.
    uint32_t handle(unsigned queue) {
        struct { Header header; DisplayInfo info; } answer{};
        Header h{};
        uint32_t result = kErrUnspecified;
        size_t size = sizeof(Header);
        if (read(0, &h, sizeof h)) {
            try {
                result = queue == kControl ? control(h.type, answer.info) : pointer(h.type);
            } catch (const std::bad_alloc&) {
                result = kErrMemory;
            }
        }
        if (result == kOkDisplayInfo) size = sizeof answer;
        answer.header.type = result;
        if (h.flags & kFence) {
            answer.header.flags = kFence;
            answer.header.fence = h.fence;
            answer.header.context = h.context;
        }
        auto* src = reinterpret_cast<const uint8_t*>(&answer);
        const bool ok = out_.each(mem_, 0, size, [&](uint8_t* p, uint64_t n) {
            std::memcpy(p, src, n);
            src += n;
            return true;
        });
        return ok ? uint32_t(size) : 0;
    }

    uint32_t control(uint32_t type, DisplayInfo& info) {
        switch (type) {
        case kGetDisplayInfo:
            info.screens[0] = {{0, 0, layout::kScreenWidth, layout::kScreenHeight}, 1, 0};
            return kOkDisplayInfo;
        case kCreate2d: return create();
        case kUnref: {
            Attach c;   // same shape: an id and padding
            if (!body(c)) return kErrUnspecified;
            auto it = resources_.find(c.id);
            if (it == resources_.end()) return kErrResource;
            if (shown_ == c.id) show(0, {});
            used_pixels_ -= it->second.pixels.size();
            resources_.erase(it);
            return kOk;
        }
        case kSetScanout: {
            SetScanout c;
            if (!body(c)) return kErrUnspecified;
            if (c.scanout != 0) return kErrScanout;
            if (c.id == 0) return show(0, {}), kOk;
            Resource* r = find(c.id);
            if (!r) return kErrResource;
            if (!inside(c.rect, r->w, r->h) || !c.rect.w || !c.rect.h) return kErrParameter;
            show(c.id, c.rect);
            return kOk;
        }
        case kFlush: {
            Flush c;
            if (!body(c)) return kErrUnspecified;
            Resource* r = find(c.id);
            if (!r) return kErrResource;
            if (!inside(c.rect, r->w, r->h)) return kErrParameter;
            if (c.id == shown_) draw(*r, c.rect);
            return kOk;
        }
        case kTransfer: return transfer();
        case kAttach: return attach_backing();
        case kDetach: {
            Attach c;
            if (!body(c)) return kErrUnspecified;
            Resource* r = find(c.id);
            if (!r) return kErrResource;
            r->backing.clear();
            r->backing_size = 0;
            return kOk;
        }
        default: return kErrUnspecified;   // 3D and others that are not offered
        }
    }

    uint32_t create() {
        Create2d c;
        if (!body(c)) return kErrUnspecified;
        if (c.id == 0 || find(c.id)) return kErrResource;
        // Blue, green, red, alpha or unused: the only formats Linux uses on a PC.
        if (c.format != 1 && c.format != 2) return kErrParameter;
        if (!c.w || !c.h || c.w > kMaxSide || c.h > kMaxSide) return kErrParameter;
        const uint64_t pixels = uint64_t(c.w) * c.h;
        if (resources_.size() >= kMaxResources || pixels > kMaxPixels - used_pixels_) return kErrMemory;
        Resource r;
        r.w = c.w;
        r.h = c.h;
        r.pixels.resize(size_t(pixels));
        resources_.emplace(c.id, std::move(r));
        used_pixels_ += pixels;
        return kOk;
    }

    uint32_t attach_backing() {
        Attach c;
        if (!body(c)) return kErrUnspecified;
        Resource* r = find(c.id);
        if (!r) return kErrResource;
        if (!r->backing.empty()) return kErrUnspecified;
        // One entry per page is the most a driver can need.
        if (c.count > r->pixels.size() * 4 / 4096 + 2) return kErrParameter;
        std::vector<Entry> entries(c.count);
        if (!read(sizeof(Header) + sizeof c, entries.data(), entries.size() * sizeof(Entry))) return kErrUnspecified;
        std::vector<Resource::Piece> pieces;
        pieces.reserve(entries.size());
        uint64_t size = 0;
        for (const Entry& e : entries) {
            if (!e.len) continue;
            if (!mem_.translate(e.gpa, e.len)) return kErrParameter;
            pieces.push_back({size, e.gpa, e.len});
            size += e.len;
        }
        r->backing = std::move(pieces);
        r->backing_size = size;
        return kOk;
    }

    // Guest memory to resource. Rows in guest memory are as long as the resource is wide.
    uint32_t transfer() {
        Transfer c;
        if (!body(c)) return kErrUnspecified;
        Resource* r = find(c.id);
        if (!r) return kErrResource;
        if (!inside(c.rect, r->w, r->h)) return kErrParameter;
        if (!c.rect.w || !c.rect.h) return kOk;
        const uint64_t stride = uint64_t(r->w) * 4, row = uint64_t(c.rect.w) * 4;
        const uint64_t needed = stride * (c.rect.h - 1) + row;
        if (needed > r->backing_size || c.offset > r->backing_size - needed) return kErrParameter;
        for (uint32_t y = 0; y < c.rect.h; ++y) {
            auto* dst = reinterpret_cast<uint8_t*>(&r->pixels[size_t(c.rect.y + y) * r->w + c.rect.x]);
            uint64_t from = c.offset + stride * y, left = row;
            auto piece = std::upper_bound(r->backing.begin(), r->backing.end(), from,
                                          [](uint64_t v, const Resource::Piece& p) { return v < p.start; }) - 1;
            while (left) {
                const uint64_t skip = from - piece->start, n = std::min(left, piece->len - skip);
                const uint8_t* src = mem_.translate(piece->gpa + skip, n);
                if (!src) return kErrParameter;
                std::memcpy(dst, src, size_t(n));
                dst += n;
                from += n;
                left -= n;
                ++piece;
            }
        }
        return kOk;
    }

    uint32_t pointer(uint32_t type) {
        Cursor c;
        if (type == kMoveCursor) return kOk;   // it is always where the Windows pointer is
        if (type != kUpdateCursor || !body(c)) return kErrUnspecified;
        if (c.id == 0) return screen_.set_pointer(nullptr, 0, 0), kOk;
        Resource* r = find(c.id);
        if (!r) return kErrResource;
        if (r->w != kPointerSide || r->h != kPointerSide) return kErrParameter;
        screen_.set_pointer(r->pixels.data(), std::min(c.hot_x, kPointerSide - 1), std::min(c.hot_y, kPointerSide - 1));
        return kOk;
    }

    Resource* find(uint32_t id) {
        auto it = resources_.find(id);
        return it == resources_.end() ? nullptr : &it->second;
    }

    void show(uint32_t id, Rect rect) {
        if (rect.w != view_.w || rect.h != view_.h) screen_.set_mode(rect.w, rect.h);
        shown_ = id;
        view_ = rect;
        if (id) draw(*find(id), rect);
    }

    // Shows the part of rect (in resource coordinates) that is on the screen.
    void draw(const Resource& r, const Rect& rect) {
        const uint32_t x0 = std::max(rect.x, view_.x), x1 = std::min(rect.x + rect.w, view_.x + view_.w);
        const uint32_t y0 = std::max(rect.y, view_.y), y1 = std::min(rect.y + rect.h, view_.y + view_.h);
        if (x0 >= x1 || y0 >= y1) return;
        screen_.update(x0 - view_.x, y0 - view_.y, x1 - x0, y1 - y0, &r.pixels[size_t(y0) * r.w + x0], r.w);
    }

    GuestMemory& mem_;
    Screen& screen_;
    std::mutex mutex_;
    VirtioMmio virtio_;
    SegList in_, out_;
    std::map<uint32_t, Resource> resources_;
    uint64_t used_pixels_ = 0;
    uint32_t shown_ = 0;   // resource on the screen, 0 for none
    Rect view_{};          // the part of it that is shown
};

}  // namespace

std::unique_ptr<VirtioGpu> VirtioGpu::create(GuestMemory& mem, IrqLines& irq, Screen& screen) {
    return std::make_unique<Gpu>(mem, irq, screen);
}

}  // namespace vw
