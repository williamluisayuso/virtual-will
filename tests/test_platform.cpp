// Tests for src/platform through the public interfaces only.
#include <windows.h>
#include <atomic>
#include <exception>
#include <mutex>
#include <random>
#include <thread>
#include <vector>
#include "check.h"
#include "vw/layout.h"
#include "vw/platform.h"

using namespace vw;

namespace {

struct FakeSink : ApicSink {
    std::mutex mu;
    std::vector<ApicMessage> sent;
    void send(const ApicMessage& m) override {
        std::lock_guard l(mu);
        sent.push_back(m);
    }
    size_t count() { std::lock_guard l(mu); return sent.size(); }
};

struct FakeIrq : IrqLines {
    std::atomic<int> rises{0}, falls{0}, other{0};
    void set_irq(unsigned gsi, bool level) override {
        if (gsi != layout::kGsiPit) ++other;
        else if (level) ++rises;
        else ++falls;
    }
};

struct FakeControl : VmControl {
    std::vector<int> codes;
    static constexpr int kReset = -1000;
    void request_stop(int c) override { codes.push_back(c); }
    void request_reset() override { codes.push_back(kReset); }
    bool took(int code) {   // exactly one request with this code since last asked
        const bool ok = codes.size() == 1 && codes[0] == code;
        codes.clear();
        return ok;
    }
};

double now_s() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return double(c.QuadPart) / double(f.QuadPart);
}

// ---- IOAPIC ------------------------------------------------------------------

constexpr uint32_t kMask = 1 << 16, kLevel = 1 << 15, kRirr = 1 << 14, kLow = 1 << 13,
                   kLogical = 1 << 11;

struct Io {
    FakeSink sink;
    Bus bus;
    std::unique_ptr<IoApic> io = IoApic::create(sink);
    Io() { io->attach(bus); }
    uint32_t rd(uint8_t reg) {
        bus.mmio_write(layout::kIoApicBase, 4, reg);
        return uint32_t(bus.mmio_read(layout::kIoApicBase + 0x10, 4));
    }
    void wr(uint8_t reg, uint32_t v) {
        bus.mmio_write(layout::kIoApicBase, 4, reg);
        bus.mmio_write(layout::kIoApicBase + 0x10, 4, v);
    }
    void low(unsigned pin, uint32_t v) { wr(uint8_t(0x10 + pin * 2), v); }
    uint32_t low(unsigned pin) { return rd(uint8_t(0x10 + pin * 2)); }
    void high(unsigned pin, uint32_t v) { wr(uint8_t(0x11 + pin * 2), v); }
};

void test_ioapic_registers() {
    Io t;
    CHECK(t.rd(0) == uint32_t(layout::kIoApicId) << 24);
    CHECK(t.rd(1) == 0x00170011);
    CHECK(t.rd(2) == uint32_t(layout::kIoApicId) << 24);
    for (unsigned p = 0; p < 24; ++p) {
        CHECK(t.low(p) == kMask);
        CHECK(t.rd(uint8_t(0x11 + p * 2)) == 0);
    }
    t.wr(0, 0xFFFFFFFF);
    CHECK(t.rd(0) == 0x0F000000);
    CHECK(t.rd(2) == 0x0F000000);
    t.wr(1, 0);
    CHECK(t.rd(1) == 0x00170011);
    t.low(3, 0xFFFFFFFF);
    CHECK(t.low(3) == 0x1AFFF);          // status and remote IRR are read-only
    t.high(3, 0xFFFFFFFF);
    CHECK(t.rd(0x17) == 0xFF000000);
    CHECK(t.low(3) == 0x1AFFF);
    CHECK(t.rd(0x40) == 0 && t.rd(0xFF) == 0 && t.rd(3) == 0 && t.rd(0x0F) == 0);
    t.wr(0x40, 0x1234);                  // past the last entry: ignored
    CHECK(t.low(23) == kMask);

    // Other widths.
    const uint64_t b = layout::kIoApicBase;
    t.bus.mmio_write(b, 1, 0x20);
    CHECK(t.bus.mmio_read(b, 4) == 0x20);
    CHECK(t.bus.mmio_read(b, 8) == 0x20);
    t.bus.mmio_write(b + 0x10, 4, kMask | 0x55);
    t.bus.mmio_write(b + 0x10, 1, 0x66);
    CHECK(t.bus.mmio_read(b + 0x10, 4) == (kMask | 0x66));
    CHECK(t.bus.mmio_read(b + 0x12, 2) == 1);
    CHECK(t.bus.mmio_read(b + 0x10, 8) == (kMask | 0x66));
    t.bus.mmio_write(b + 0x10, 8, 0xFFFFFFFF00000000ull | kMask | 0x77);
    CHECK(t.low(8) == (kMask | 0x77));
    CHECK(t.rd(0x21) == 0);
    CHECK(t.bus.mmio_read(b + 0x40, 4) == 0);
    CHECK(t.sink.count() == 0);
}

void test_ioapic_edge() {
    Io t;
    t.high(4, 0xAB000000);
    t.low(4, 0x31 | kLogical | (1 << 8));
    t.io->set_irq(4, true);
    CHECK(t.sink.count() == 1);
    const ApicMessage m = t.sink.sent.at(0);
    CHECK(m.vector == 0x31 && m.delivery_mode == 1 && m.logical_dest && !m.level &&
          m.destination == 0xAB);
    t.io->set_irq(4, true);              // no new edge
    CHECK(t.sink.count() == 1);
    t.io->set_irq(4, false);
    CHECK(t.sink.count() == 1);
    t.io->set_irq(4, true);
    CHECK(t.sink.count() == 2);
    CHECK(!(t.low(4) & kRirr));
    t.io->on_eoi(0x31);
    CHECK(t.sink.count() == 2);

    // Edges while masked are lost, and unmasking a high line is not an edge.
    t.low(4, kMask | 0x31);
    t.io->set_irq(4, false);
    t.io->set_irq(4, true);
    t.low(4, 0x31);
    CHECK(t.sink.count() == 2);
    t.io->set_irq(4, false);
    t.io->set_irq(4, true);
    CHECK(t.sink.count() == 3);

    // Active-low polarity does not change what "asserted" means.
    t.io->set_irq(4, false);
    t.low(4, 0x31 | kLow);
    CHECK(t.sink.count() == 3);
    t.io->set_irq(4, true);
    CHECK(t.sink.count() == 4);
    CHECK(t.low(4) & kLow);

    t.io->set_irq(24, true);             // out of range
    t.io->set_irq(~0u, true);
    CHECK(t.sink.count() == 4);
}

void test_ioapic_level() {
    Io t;
    t.low(9, 0x50 | kLevel | kLow);
    CHECK(t.sink.count() == 0);
    t.io->set_irq(9, true);
    CHECK(t.sink.count() == 1);
    CHECK(t.sink.sent.at(0).level && t.sink.sent.at(0).vector == 0x50);
    CHECK(t.low(9) & kRirr);
    t.io->set_irq(9, false);
    t.io->set_irq(9, true);              // remote IRR holds it back
    CHECK(t.sink.count() == 1);
    t.io->on_eoi(0x51);                  // someone else's vector
    CHECK(t.sink.count() == 1 && (t.low(9) & kRirr));
    t.io->on_eoi(0x50);                  // still asserted
    CHECK(t.sink.count() == 2 && (t.low(9) & kRirr));
    t.io->set_irq(9, false);
    t.io->on_eoi(0x50);
    CHECK(t.sink.count() == 2 && !(t.low(9) & kRirr));

    // Masked while asserted, delivered on unmask.
    t.low(9, 0x50 | kLevel | kMask);
    t.io->set_irq(9, true);
    CHECK(t.sink.count() == 2);
    t.low(9, 0x50 | kLevel);
    CHECK(t.sink.count() == 3);
    // Masked during service: EOI clears remote IRR but does not deliver.
    t.low(9, 0x50 | kLevel | kMask);
    CHECK(t.low(9) & kRirr);
    t.io->on_eoi(0x50);
    CHECK(t.sink.count() == 3 && !(t.low(9) & kRirr));
    t.low(9, 0x50 | kLevel);
    CHECK(t.sink.count() == 4);
    // Unmasking with remote IRR set must wait for the EOI.
    t.low(9, 0x50 | kLevel | kMask);
    t.low(9, 0x50 | kLevel);
    CHECK(t.sink.count() == 4);
    // Linux's software EOI: mask and switch to edge, then restore.
    t.low(9, 0x50 | kMask);
    CHECK(!(t.low(9) & kRirr));
    t.low(9, 0x50 | kLevel);
    CHECK(t.sink.count() == 5);
    // Two pins sharing a vector are both serviced.
    t.low(10, 0x50 | kLevel);
    t.io->set_irq(10, true);
    CHECK(t.sink.count() == 6);
    t.io->on_eoi(0x50);
    CHECK(t.sink.count() == 8);
}

void test_ioapic_vectors() {
    Io t;
    for (uint32_t v = 0; v < 16; ++v) {
        t.low(1, v);
        t.io->set_irq(1, true);
        t.io->set_irq(1, false);
        t.low(1, v | kLevel);
        t.io->set_irq(1, true);
        CHECK(!(t.low(1) & kRirr));
        t.io->set_irq(1, false);
    }
    CHECK(t.sink.count() == 0);
    t.low(1, 16);
    t.io->set_irq(1, true);
    CHECK(t.sink.count() == 1);
    t.io->set_irq(1, false);
    for (uint32_t mode : {2u, 3u, 5u, 6u, 7u}) {   // SMI, INIT, ExtINT, reserved
        t.low(1, 0x40 | mode << 8);
        t.io->set_irq(1, true);
        t.io->set_irq(1, false);
    }
    CHECK(t.sink.count() == 1);
    t.low(1, 4 << 8 | kLevel);                     // NMI is always an edge
    t.io->set_irq(1, true);
    CHECK(t.sink.count() == 2);
    CHECK(t.sink.sent.at(1).delivery_mode == 4 && !t.sink.sent.at(1).level);
    CHECK(!(t.low(1) & kRirr));
}

void test_ioapic_random_threads() {
    Io t;
    std::atomic<bool> quit{false};
    std::thread lines([&] {
        std::mt19937 r(1);
        while (!quit) t.io->set_irq(r() % 26, r() & 1);
    });
    std::thread eoi([&] {
        std::mt19937 r(2);
        while (!quit) t.io->on_eoi(uint8_t(r()));
    });
    std::mt19937_64 r(3);
    bool sane = true;
    for (int i = 0; i < 200000; ++i) {
        const unsigned size = 1u << (r() % 4);
        // Mostly the two registers, sometimes anywhere in the page.
        const uint64_t off = r() % 8 ? (r() % 2) * 0x10 + r() % 4 : r() % 0x1000;
        if (r() % 2) t.bus.mmio_write(layout::kIoApicBase + off, size, r());
        else t.bus.mmio_read(layout::kIoApicBase + off, size);
        if (i % 1000 == 0) sane &= t.rd(1) == 0x00170011;
    }
    quit = true;
    lines.join();
    eoi.join();
    CHECK(sane);
    CHECK(t.sink.count() > 0);
    bool legal = true;
    for (auto& m : t.sink.sent)
        legal &= m.delivery_mode == 4 ? !m.level
                                      : m.delivery_mode <= 1 && m.vector >= 16;
    CHECK(legal);
}

// ---- Legacy platform ---------------------------------------------------------

struct Pc {
    FakeIrq irq;
    FakeControl ctl;
    Bus bus;
    std::unique_ptr<LegacyPlatform> p;
    explicit Pc(uint64_t ram = 256ull << 20) : p(LegacyPlatform::create(irq, ctl, ram)) {
        p->attach(bus);
    }
    uint8_t in(uint16_t port) { return uint8_t(bus.pio_read(port, 1)); }
    void out(uint16_t port, uint32_t v) { bus.pio_write(port, 1, v); }
    uint8_t cmos(uint8_t i) { out(0x70, i); return in(0x71); }
    void cmos(uint8_t i, uint8_t v) { out(0x70, i); out(0x71, v); }
    void pit(unsigned ch, uint8_t ctl_low, uint16_t count) {   // lobyte/hibyte
        out(0x43, ch << 6 | 0x30 | ctl_low);
        out(uint16_t(0x40 + ch), count & 0xFF);
        out(uint16_t(0x40 + ch), count >> 8);
    }
    uint16_t in16(uint16_t port) {
        const uint8_t lo = in(port);
        return uint16_t(lo | in(port) << 8);
    }
    uint16_t latched(unsigned ch) {
        out(0x43, ch << 6);
        return in16(uint16_t(0x40 + ch));
    }
};

void test_bus_layout() {
    Pc t;   // attach() throws if the platform's own ranges overlap
    // Neighbours must still fit.
    Bus& b = t.bus;
    struct Null : PioDevice {
        uint32_t pio_read(uint16_t, unsigned) override { return 0; }
        void pio_write(uint16_t, unsigned, uint32_t) override {}
    } n;
    b.add_pio(layout::kCom1, 8, &n);
    b.add_pio(0x62, 2, &n);
    b.add_pio(0xCF8, 1, &n);
    CHECK_THROWS(b.add_pio(0x60, 1, &n));
    CHECK_THROWS(b.add_pio(0x61, 1, &n));
    CHECK_THROWS(b.add_pio(0x64, 1, &n));
}

void test_pic() {
    Pc t;
    CHECK(t.in(0x21) == 0xFF && t.in(0xA1) == 0xFF);
    // Linux probe_8259A().
    t.out(0xA1, 0xFF);
    t.out(0x21, 0xFB);
    CHECK(t.in(0x21) == 0xFB);
    // init_8259A(): ICW bytes must not land in the mask.
    for (uint16_t base : {0x20, 0xA0}) {
        t.out(uint16_t(base + 1), 0xFF);
        t.out(base, 0x11);
        CHECK(t.in(uint16_t(base + 1)) == 0);
        t.out(uint16_t(base + 1), 0x30);
        t.out(uint16_t(base + 1), 0x04);
        t.out(uint16_t(base + 1), 0x01);
        CHECK(t.in(uint16_t(base + 1)) == 0);
        t.out(uint16_t(base + 1), 0xA5);
        CHECK(t.in(uint16_t(base + 1)) == 0xA5);
        t.out(base, 0x12);                     // single, no ICW4
        t.out(uint16_t(base + 1), 0x30);
        t.out(uint16_t(base + 1), 0x5A);
        CHECK(t.in(uint16_t(base + 1)) == 0x5A);
        for (uint8_t ocw : {0x0A, 0x0B, 0x0C, 0x20, 0x60}) {   // IRR, ISR, poll, EOI
            t.out(base, ocw);
            CHECK(t.in(base) == 0);
        }
        CHECK(t.in(uint16_t(base + 1)) == 0x5A);
    }
    t.bus.pio_write(0x4D0, 2, 0xFFFF);
    CHECK(t.bus.pio_read(0x4D0, 2) == 0xDEF8);
    CHECK(t.irq.rises == 0 && t.irq.other == 0);
}

void test_pit_registers() {
    Pc t;
    // Access modes and the status byte, on channel 1 whose gate is always high.
    t.out(0x43, 0xC0 | 0x20 | 0x04);           // status, before anything is written
    CHECK((t.in(0x41) & 0x40) == 0x40);
    t.pit(1, 2 << 1, 0);                       // mode 2, count 65536
    t.out(0x43, 0xC0 | 0x04);                  // latch count and status
    CHECK((t.in(0x41) & 0x7F) == (0x30 | 2 << 1));
    const uint16_t c1 = t.in16(0x41);
    CHECK(c1 == 0 || c1 > 0xE000);
    // A latched value stays put while time passes, and a second latch is ignored.
    t.out(0x43, 1 << 6);
    Sleep(5);
    t.out(0x43, 1 << 6);
    const uint16_t held = t.in16(0x41);
    const uint16_t live = t.latched(1);
    CHECK(uint16_t(held - live) > 3000);
    // Low byte only: count 0x80, so the value never exceeds it.
    t.out(0x43, 1 << 6 | 1 << 4 | 2 << 1);
    t.out(0x41, 0x80);
    bool ok = true;
    for (int i = 0; i < 1000; ++i) { const uint8_t v = t.in(0x41); ok &= v >= 1 && v <= 0x80; }
    CHECK(ok);
    // High byte only.
    t.out(0x43, 1 << 6 | 2 << 4 | 2 << 1);
    t.out(0x41, 0x10);
    ok = true;
    for (int i = 0; i < 1000; ++i) ok &= t.in(0x41) <= 0x10;
    CHECK(ok);
    // BCD digits stay decimal and below the count.
    t.pit(1, 2 << 1 | 1, 0x0500);
    ok = true;
    for (int i = 0; i < 1000; ++i) {
        const uint16_t v = t.latched(1);
        for (int s = 0; s < 16; s += 4) ok &= (v >> s & 15) <= 9;
        ok &= v >= 1 && v <= 0x0500;
    }
    CHECK(ok);
    // Mode 3 counts by two, so it always reads even.
    t.pit(1, 3 << 1, 1000);
    ok = true;
    for (int i = 0; i < 1000; ++i) { const uint16_t v = t.latched(1); ok &= !(v & 1) && v <= 1000; }
    CHECK(ok);
    // Modes 6 and 7 are 2 and 3.
    t.pit(1, 7 << 1, 1000);
    t.out(0x43, 0xC0 | 0x20 | 0x04);
    CHECK((t.in(0x41) & 0x0E) == 3 << 1);
    CHECK(t.in(0x43) == 0xFF);
    CHECK(t.irq.rises == 0);                   // never started
}

void test_pit_channel2() {
    Pc t;
    CHECK((t.in(0x61) & 0xCF) == 0);
    t.out(0x61, 0xFF);
    CHECK((t.in(0x61) & 0xCF) == 0x0F);

    // Linux pit_calibrate_tsc(): mode 0, about 50 ms, poll OUT2 in bit 5.
    t.out(0x61, 1);
    const double t0 = now_s();
    t.pit(2, 0, 59659);
    CHECK(!(t.in(0x61) & 0x20));
    while (!(t.in(0x61) & 0x20) && now_s() - t0 < 2) {}
    const double took = now_s() - t0;
    std::printf("  channel 2: 50.000 ms measured as %.3f ms\n", took * 1e3);
    CHECK(took >= 0.0499 && took < 0.070);     // never early; late only if descheduled
    CHECK(t.in(0x61) & 0x20);                  // stays high

    // Linux quick_pit_calibrate() reads the running count unlatched.
    t.pit(2, 0, 0xFFFF);
    CHECK(t.in16(0x42) > 0xF000);

    // Count rate against the host clock. The bounds bracket each latch.
    t.pit(2, 0, 0xFFFF);
    const double a0 = now_s();
    const uint16_t c0 = t.latched(2);
    const double a1 = now_s();
    Sleep(20);
    const double b0 = now_s();
    const uint16_t c1 = t.latched(2);
    const double b1 = now_s();
    const double ticks = uint16_t(c0 - c1);
    CHECK(ticks >= (b0 - a1) * 1193182 - 2 && ticks <= (b1 - a0) * 1193182 + 2);

    // Gate low pauses mode 0.
    t.pit(2, 0, 0xFFFF);
    t.out(0x61, 0);
    const uint16_t p0 = t.latched(2);
    Sleep(5);
    CHECK(t.latched(2) == p0);
    CHECK(!(t.in(0x61) & 0x20));
    t.out(0x61, 1);
    Sleep(5);
    CHECK(uint16_t(p0 - t.latched(2)) > 3000);
    // The first byte of a new count stops mode 0 and drops OUT.
    t.pit(2, 0, 1);
    Sleep(1);
    CHECK(t.in(0x61) & 0x20);
    t.out(0x42, 0xFF);
    CHECK(!(t.in(0x61) & 0x20));

    // Mode 1 starts on a rising gate, not on the count.
    t.out(0x61, 0);
    t.pit(2, 1 << 1, 11932);                   // 10 ms
    CHECK(t.in(0x61) & 0x20);
    t.out(0x61, 1);
    CHECK(!(t.in(0x61) & 0x20));
    Sleep(15);
    CHECK(t.in(0x61) & 0x20);

    // Mode 3 is a square wave with a 50% duty cycle; gate low holds OUT high.
    t.pit(2, 3 << 1, 1193);
    int high = 0, total = 0;
    const double end = now_s() + 0.05;
    while (now_s() < end) { high += (t.in(0x61) & 0x20) != 0; ++total; }
    CHECK(high > total * 0.35 && high < total * 0.65);
    t.out(0x61, 0);
    bool held = true;
    for (int i = 0; i < 1000; ++i) held &= (t.in(0x61) & 0x20) != 0;
    CHECK(held);

    // The refresh bit keeps toggling, so delay loops based on it end.
    int toggles = 0;
    uint8_t last = t.in(0x61) & 0x10;
    const double r0 = now_s();
    while (toggles < 100 && now_s() - r0 < 2) {
        const uint8_t v = t.in(0x61) & 0x10;
        toggles += v != last;
        last = v;
    }
    CHECK(toggles == 100);
}

double cpu_s() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    auto s = [](FILETIME f) { return double(uint64_t(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 1e7; };
    return s(k) + s(u);
}

void test_pit_irq() {
    Pc t;
    t.pit(0, 2 << 1, 1193);
    Sleep(20);
    CHECK(t.irq.rises == 0);                   // not started yet
    t.p->start();
    t.p->start();                              // harmless

    for (uint8_t mode : {2, 3}) {
        t.pit(0, uint8_t(mode << 1), 1193);    // 1000.15 Hz
        const int r0 = t.irq.rises;
        const double t0 = now_s(), cpu0 = cpu_s();
        Sleep(2000);
        const double dt = now_s() - t0;
        const double rate = (t.irq.rises - r0) / dt;
        std::printf("  mode %d: %.1f Hz, %.1f%% CPU\n", mode, rate, (cpu_s() - cpu0) / dt * 100);
        CHECK(rate > 970 && rate < 1030);
        CHECK(cpu_s() - cpu0 < dt * 0.5);      // sleeping, not spinning
    }
    // 100 Hz.
    t.pit(0, 2 << 1, 11932);
    int r0 = t.irq.rises;
    Sleep(1000);
    int n = t.irq.rises - r0;
    CHECK(n >= 80 && n <= 120);

    // One-shot modes fire once per load. Linux reloads mode 4 without a new
    // control word.
    for (uint8_t mode : {0, 4}) {
        t.out(0x43, 0x30 | mode << 1);
        Sleep(20);
        r0 = t.irq.rises;
        for (int i = 1; i <= 3; ++i) {
            t.out(0x40, 11932 & 0xFF);
            t.out(0x40, 11932 >> 8);           // 10 ms
            CHECK(t.irq.rises == r0 + i - 1);
            Sleep(60);
            CHECK(t.irq.rises == r0 + i);
        }
        Sleep(100);                            // the count wraps silently
        CHECK(t.irq.rises == r0 + 3);
    }
    // Modes 1 and 5 need a gate edge that channel 0 never gets.
    r0 = t.irq.rises;
    t.pit(0, 1 << 1, 100);
    Sleep(20);
    t.pit(0, 5 << 1, 100);
    Sleep(20);
    CHECK(t.irq.rises == r0);

    // Tiny counts are throttled.
    for (uint16_t count : {1, 2, 20}) {
        t.pit(0, 2 << 1, count);
        r0 = t.irq.rises;
        const double t0 = now_s(), cpu0 = cpu_s();
        Sleep(500);
        const double dt = now_s() - t0;
        n = t.irq.rises - r0;
        CHECK(n > 50 && n <= dt * 4100 + 5);
        CHECK(cpu_s() - cpu0 < dt * 0.7);
    }

    // Host sleep, imitated by a stopped thread: 1000 ticks are missed and at
    // most 100 may be made up.
    t.pit(0, 2 << 1, 1193);
    t.p->stop();
    r0 = t.irq.rises;
    Sleep(1000);
    CHECK(t.irq.rises == r0);                  // silent after stop()
    const double t1 = now_s();
    t.p->start();
    Sleep(500);
    n = t.irq.rises - r0;
    std::printf("  after a 1 s stall: %d interrupts in 0.5 s\n", n);
    CHECK(n > 520 && n <= (now_s() - t1) * 1001 + 105);

    t.p->stop();
    t.p->stop();
    CHECK(t.irq.rises == t.irq.falls && t.irq.other == 0);
    for (int i = 0; i < 50; ++i) { t.p->start(); t.p->stop(); }
    t.p->start();
    t.p.reset();                               // joins while running
    r0 = t.irq.rises;
    Sleep(30);
    CHECK(t.irq.rises == r0);
}

int unbcd(uint8_t v) { return (v >> 4) * 10 + (v & 15); }

void test_rtc() {
    Pc t;
    CHECK(t.cmos(0x0B) == 0x02);
    CHECK((t.cmos(0x0A) & 0x7F) == 0x26);
    CHECK(t.cmos(0x0D) == 0x80);

    // All four formats against the host clock, retried if the minute changes.
    for (uint8_t b : {0x00, 0x02, 0x04, 0x06}) {
        t.cmos(0x0B, b);
        CHECK(t.cmos(0x0B) == b);
        auto dec = [&](uint8_t v) { return b & 4 ? int(v) : unbcd(v); };
        SYSTEMTIME s, e;
        int sec, min, wd, day, mon, year, cent;
        uint8_t hr;
        do {
            GetSystemTime(&s);
            sec = dec(t.cmos(0)); min = dec(t.cmos(2)); hr = t.cmos(4);
            wd = dec(t.cmos(6)); day = dec(t.cmos(7)); mon = dec(t.cmos(8));
            year = dec(t.cmos(9)); cent = dec(t.cmos(0x32));
            GetSystemTime(&e);
        } while (s.wMinute != e.wMinute);
        CHECK(sec >= s.wSecond && sec <= e.wSecond + 1);
        CHECK(min == s.wMinute && wd == s.wDayOfWeek + 1 && day == s.wDay && mon == s.wMonth);
        CHECK(cent * 100 + year == s.wYear);
        if (b & 2) {
            CHECK(dec(hr) == s.wHour);
        } else {
            const int h12 = dec(hr & 0x7F);
            CHECK(h12 >= 1 && h12 <= 12);
            CHECK(h12 % 12 + (hr & 0x80 ? 12 : 0) == s.wHour);
        }
    }
    t.cmos(0x0B, 0x02);

    // Time registers and status C/D ignore writes; UIP is read-only.
    const uint8_t year = t.cmos(9);
    t.cmos(9, uint8_t(year ^ 0x11));
    CHECK(t.cmos(9) == year);
    t.cmos(0x0D, 0);
    CHECK(t.cmos(0x0D) == 0x80);
    t.cmos(0x0B, 0x82);                        // SET stops updates
    t.cmos(0x0A, 0xFF);
    CHECK(t.cmos(0x0A) == 0x7F);
    t.cmos(0x0B, 0x02);

    // Waiting for UIP to rise and to fall both end.
    double t0 = now_s();
    while (!(t.cmos(0x0A) & 0x80) && now_s() - t0 < 5) {}
    CHECK(now_s() - t0 < 5);
    t0 = now_s();
    while ((t.cmos(0x0A) & 0x80) && now_s() - t0 < 1) {}
    CHECK(now_s() - t0 < 0.5);
    // The update-ended flag appears once per second and clears when read.
    t.cmos(0x0C);
    t0 = now_s();
    while (!(t.cmos(0x0C) & 0x10) && now_s() - t0 < 5) {}
    CHECK(now_s() - t0 < 1.5);
    CHECK(!(t.cmos(0x0C) & 0x80));

    // Memory size and NVRAM.
    auto cmos16 = [](Pc& p, uint8_t i) { return p.cmos(i) | p.cmos(uint8_t(i + 1)) << 8; };
    CHECK(cmos16(t, 0x15) == 640);
    CHECK(cmos16(t, 0x17) == 0xFFFF && cmos16(t, 0x30) == 0xFFFF);
    CHECK(cmos16(t, 0x34) == 240 * 16);
    Pc small(16ull << 20), big(3ull << 30), none(0);
    CHECK(cmos16(small, 0x17) == 15 * 1024 && cmos16(small, 0x34) == 0);
    CHECK(cmos16(big, 0x34) == (3072 - 16) * 16);
    CHECK(cmos16(none, 0x17) == 0 && cmos16(none, 0x34) == 0);
    for (int i = 0x40; i < 0x80; ++i) t.cmos(uint8_t(i), uint8_t(i * 7));
    bool ok = true;
    for (int i = 0x40; i < 0x80; ++i) ok &= t.cmos(uint8_t(i | 0x80)) == uint8_t(i * 7);
    CHECK(ok);
    t.bus.pio_write(0x70, 2, 0x9950);          // index and data in one access
    CHECK(t.cmos(0x50) == 0x99);
    CHECK(t.in(0x70) == 0xFF);
}

void test_power() {
    Pc t;
    using namespace layout;
    CHECK(t.bus.pio_read(kPm1aEvt, 2) == 0);
    t.bus.pio_write(kPm1aEvt, 2, 0xFFFF);
    CHECK(t.bus.pio_read(kPm1aEvt, 2) == 0);
    // ACPICA verifies that an enable bit sticks.
    t.bus.pio_write(kPm1aEvt + 2, 2, 0x0020);
    CHECK(t.bus.pio_read(kPm1aEvt + 2, 2) == 0x0020);
    CHECK(t.bus.pio_read(kPm1aEvt, 4) == 0x00200000);
    t.out(kPm1aEvt + 3, 0x01);
    CHECK(t.bus.pio_read(kPm1aEvt + 2, 2) == 0x0120);

    CHECK(t.bus.pio_read(kPm1aCnt, 2) == 1);   // SCI_EN
    t.bus.pio_write(kPm1aCnt, 2, 0);
    CHECK(t.bus.pio_read(kPm1aCnt, 2) == 1 && t.in(kPm1aCnt) == 1);
    for (uint32_t typ = 0; typ < 8; ++typ) {
        t.bus.pio_write(kPm1aCnt, 2, typ << 10 | 1);      // no SLP_EN
        CHECK(t.ctl.codes.empty());
        CHECK(t.bus.pio_read(kPm1aCnt, 2) == (typ << 10 | 1));
        t.bus.pio_write(kPm1aCnt, 2, typ << 10 | 1 << 13 | 1);
        CHECK(typ == kS5SleepType ? t.ctl.took(0) : t.ctl.codes.empty());
        CHECK(!(t.bus.pio_read(kPm1aCnt, 2) & 1 << 13));  // SLP_EN reads as 0
    }
    t.out(kPm1aCnt + 1, kS5SleepType << 2 | 1 << 5);      // high byte alone
    CHECK(t.ctl.took(0));

    // PM timer rate.
    const double a0 = now_s();
    const uint32_t c0 = t.bus.pio_read(kPmTimer, 4);
    const double a1 = now_s();
    Sleep(200);
    const double b0 = now_s();
    const uint32_t c1 = t.bus.pio_read(kPmTimer, 4);
    const double b1 = now_s();
    const double ticks = uint32_t(c1 - c0);
    CHECK(ticks >= (b0 - a1) * 3579545 - 2 && ticks <= (b1 - a0) * 3579545 + 2);
    t.bus.pio_write(kPmTimer, 4, 0);
    CHECK(t.bus.pio_read(kPmTimer, 4) - c1 < 0x10000000);
    const uint32_t hi = t.bus.pio_read(kPmTimer + 2, 2);
    const uint32_t full = t.bus.pio_read(kPmTimer, 4);
    CHECK((full >> 16) - hi <= 2);
    bool monotonic = true;
    uint32_t prev = t.bus.pio_read(kPmTimer, 4);
    for (int i = 0; i < 100000; ++i) {
        const uint32_t v = t.bus.pio_read(kPmTimer, 4);
        monotonic &= int32_t(v - prev) >= 0;
        prev = v;
    }
    CHECK(monotonic);
}

void test_reset_ports() {
    Pc t;
    // Linux i8042_flush(): bounded, then "no controller".
    CHECK(t.in(0x64) == 0xFF && t.in(0x60) == 0xFF);
    for (int v = 0; v < 256; ++v) {
        t.out(0x64, uint32_t(v));
        CHECK(v == 0xFE ? t.ctl.took(FakeControl::kReset) : t.ctl.codes.empty());
        t.out(0x60, uint32_t(v));
        CHECK(t.ctl.codes.empty());
    }
    // Linux reboot through 0xCF9: arm, then trigger.
    t.out(0xCF9, 0x02);
    CHECK(t.ctl.codes.empty() && t.in(0xCF9) == 0x02);
    t.out(0xCF9, 0x06);
    CHECK(t.ctl.took(FakeControl::kReset));
    CHECK(t.in(0xCF9) == 0x02);
    t.out(0xCF9, 0x0E);
    CHECK(t.ctl.took(FakeControl::kReset));
    // PCI configuration probing is not a reset.
    t.bus.pio_write(0xCF8, 4, 0x80000600);
    CHECK(t.ctl.codes.empty());
    CHECK(t.bus.pio_read(0xCF8, 4) == 0xFFFFFFFF);

    for (int v : {0, 1, 42, 255}) {
        t.out(layout::kDebugExit, uint32_t(v));
        CHECK(t.ctl.took(v));
    }
    t.bus.pio_write(layout::kDebugExit, 4, 0x12345678);
    CHECK(t.ctl.took(0x78));
    t.bus.pio_write(layout::kDebugExit, 2, 0x0107);
    CHECK(t.ctl.took(7));
    t.out(layout::kDebugExit + 1, 9);
    CHECK(t.ctl.codes.empty());
}

void test_random_pio() {
    Pc t;
    t.p->start();
    const uint16_t ports[] = {0x20, 0x21, 0xA0, 0xA1, 0x4D0, 0x4D1, 0x40, 0x41, 0x42, 0x43,
                              0x60, 0x61, 0x64, 0x70, 0x71, 0xCF9, 0xF4, 0xF5, 0xF6, 0xF7,
                              0x600, 0x601, 0x602, 0x603, 0x604, 0x605, 0x608, 0x609, 0x60A, 0x60B};
    std::mt19937 r(7);
    const double t0 = now_s();
    for (int i = 0; i < 1000000; ++i) {
        const uint16_t port = ports[r() % std::size(ports)];
        const unsigned size = 1u << (r() % 3);
        if (r() % 2) t.bus.pio_write(port, size, r());
        else t.bus.pio_read(port, size);
    }
    const double dt = now_s() - t0;
    bool codes_ok = !t.ctl.codes.empty();
    for (int c : t.ctl.codes) codes_ok &= c == FakeControl::kReset || (c >= 0 && c <= 255);
    CHECK(codes_ok);
    CHECK(t.irq.rises <= dt * 4100 + 5);
    // Still working afterwards.
    t.pit(0, 2 << 1, 1193);
    const int r0 = t.irq.rises;
    Sleep(300);
    CHECK(t.irq.rises - r0 > 200);
    t.p->stop();
    CHECK(t.irq.rises == t.irq.falls && t.irq.other == 0);
    t.out(0x21, 0x5A);
    t.out(0x21, 0x5A);
    t.out(0x21, 0x5A);                         // at most ICW2-4 were pending
    t.out(0x21, 0x5A);
    CHECK(t.in(0x21) == 0x5A);
}

}  // namespace

int main() {
    test_ioapic_registers();
    test_ioapic_edge();
    test_ioapic_level();
    test_ioapic_vectors();
    test_ioapic_random_threads();
    test_bus_layout();
    test_pic();
    test_pit_registers();
    test_pit_channel2();
    test_pit_irq();
    test_rtc();
    test_power();
    test_reset_ports();
    test_random_pio();
    return check_summary("platform");
}
