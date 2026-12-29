// virtio-blk over virtio-mmio version 2, one request at a time.
#include "selftest.h"

namespace {

constexpr uint32_t kBase = 0xD0000000;
constexpr unsigned kGsi = 5, kQueueSize = 8;

enum Reg : uint32_t {
    Magic = 0x00, Version = 0x04, DeviceId = 0x08, DeviceFeatures = 0x10, DeviceFeaturesSel = 0x14,
    DriverFeatures = 0x20, DriverFeaturesSel = 0x24, QueueSel = 0x30, QueueNumMax = 0x34,
    QueueNum = 0x38, QueueReady = 0x44, QueueNotify = 0x50, InterruptStatus = 0x60,
    InterruptAck = 0x64, Status = 0x70, QueueDesc = 0x80, QueueDriver = 0x90, QueueDevice = 0xA0,
    ConfigCapacity = 0x100,
};
uint32_t rd(Reg r) { return mmio_read(kBase + r); }
void wr(Reg r, uint32_t v) { mmio_write(kBase + r, v); }

struct Desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct Avail { uint16_t flags, idx, ring[kQueueSize], used_event; };
struct UsedElem { uint32_t id, len; };
struct Used { uint16_t flags, idx; UsedElem ring[kQueueSize]; uint16_t avail_event; };
struct Request { uint32_t type, reserved; uint64_t sector; };

alignas(16) Desc g_desc[kQueueSize];
alignas(16) volatile Avail g_avail;
alignas(16) volatile Used g_used;
alignas(16) Request g_req;
volatile uint8_t g_status;
alignas(16) uint8_t g_original[512], g_pattern[512], g_readback[512];

unsigned g_queue_size;
uint16_t g_submitted;
bool g_dead;               // a request timed out, so the device may still own the buffers
volatile uint32_t g_irqs, g_irq_status;

void on_irq() {
    uint32_t s = rd(InterruptStatus);
    wr(InterruptAck, s);
    g_irq_status = g_irq_status | s;
    g_irqs = g_irqs + 1;
}

enum Type : uint32_t { Read = 0, Write = 1, Flush = 4 };

bool submit(Type type, uint32_t sector, uint8_t* buf) {
    if (g_dead) return false;
    g_req = {type, 0, sector};
    g_status = 0xFF;
    constexpr uint16_t kNext = 1, kDeviceWrites = 2;
    unsigned n = 0;
    g_desc[n++] = {uint32_t(&g_req), sizeof g_req, kNext, 1};
    if (type != Flush) {
        g_desc[n] = {uint32_t(buf), 512, uint16_t(kNext | (type == Read ? kDeviceWrites : 0)), uint16_t(n + 1)};
        ++n;
    }
    g_desc[n] = {uint32_t(&g_status), 1, kDeviceWrites, 0};

    unsigned slot = g_submitted % g_queue_size;
    g_avail.ring[slot] = 0;
    asm volatile("" : : : "memory");   // x86 keeps stores in order; stop only the compiler
    g_avail.idx = ++g_submitted;
    asm volatile("" : : : "memory");
    wr(QueueNotify, 0);
    if (!wait_for([] { return g_used.idx == g_submitted; }, 5000)) {
        g_dead = true;
        return false;
    }
    asm volatile("" : : : "memory");
    return g_used.ring[slot].id == 0 && g_status == 0;
}

bool same(const uint8_t* a, const uint8_t* b) {
    for (unsigned i = 0; i < 512; ++i)
        if (a[i] != b[i]) return false;
    return true;
}

// Returns false if the device cannot be used.
bool negotiate(bool& read_only, bool& can_flush) {
    if (rd(Version) != 2 || rd(DeviceId) != 2) return false;
    wr(Status, 0);
    for (Deadline d(1000); rd(Status) != 0;)
        if (d.expired()) return false;
    wr(Status, 1);          // ACKNOWLEDGE
    wr(Status, 1 | 2);      // DRIVER

    wr(DeviceFeaturesSel, 1);
    if (!(rd(DeviceFeatures) & 1)) return false;        // VIRTIO_F_VERSION_1
    wr(DeviceFeaturesSel, 0);
    uint32_t wanted = rd(DeviceFeatures) & ((1u << 5) | (1u << 9));   // RO, FLUSH
    read_only = wanted & (1u << 5);
    can_flush = wanted & (1u << 9);
    wr(DriverFeaturesSel, 0);
    wr(DriverFeatures, wanted);
    wr(DriverFeaturesSel, 1);
    wr(DriverFeatures, 1);
    wr(Status, 1 | 2 | 8);  // FEATURES_OK, which the device may refuse
    if (!(rd(Status) & 8)) return false;

    wr(QueueSel, 0);
    uint32_t max = rd(QueueNumMax);
    if (rd(QueueReady) != 0 || max < 4) return false;
    g_queue_size = max < kQueueSize ? 4 : kQueueSize;   // must be a power of two
    wr(QueueNum, g_queue_size);
    auto set_addr = [](Reg lo, const volatile void* p) {
        wr(lo, uint32_t(p));
        wr(Reg(lo + 4), 0);
    };
    set_addr(QueueDesc, g_desc);
    set_addr(QueueDriver, &g_avail);
    set_addr(QueueDevice, &g_used);
    wr(QueueReady, 1);
    wr(Status, 1 | 2 | 8 | 4);   // DRIVER_OK
    return rd(QueueReady) == 1 && rd(Status) == (1 | 2 | 8 | 4);
}

}  // namespace

void test_virtio_blk() {
    if (rd(Magic) != 0x74726976) return skip("virtio-blk", "no disk");

    set_handler(kVecVirtio, on_irq);
    ioapic_route(kGsi, kVecVirtio);
    bool read_only = false, can_flush = false;
    if (check("virtio-negotiate", negotiate(read_only, can_flush))) {
        uint64_t sectors = rd(ConfigCapacity) | uint64_t(rd(Reg(ConfigCapacity + 4))) << 32;
        if (sectors < 2) {
            skip("virtio-read", "disk has no sector 1");
        } else if (check("virtio-read", submit(Read, 1, g_original))) {
            check("virtio-interrupt",
                  wait_for([] { return g_irqs != 0 && (g_irq_status & 1); }, 1000));
            if (read_only) {
                skip("virtio-write", "disk is read-only");
            } else {
                // Derived from the old contents, so it always differs from them.
                for (unsigned i = 0; i < 512; ++i) g_pattern[i] = uint8_t(~g_original[i] ^ (i >> 8));
                bool wrote = submit(Write, 1, g_pattern);
                if (can_flush) wrote = submit(Flush, 0, nullptr) && wrote;
                check("virtio-write", wrote);
                check("virtio-readback", submit(Read, 1, g_readback) && same(g_readback, g_pattern));
                // Restore even if the checks above failed.
                bool restored = submit(Write, 1, g_original);
                if (can_flush) restored = submit(Flush, 0, nullptr) && restored;
                restored = submit(Read, 1, g_readback) && restored;
                check("virtio-restore", restored && same(g_readback, g_original));
            }
        }
    }
    wr(Status, 0);
    ioapic_mask(kGsi);
}
