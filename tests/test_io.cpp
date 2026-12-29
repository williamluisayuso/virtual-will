// Unit tests for src/io: 16550A serial port and virtio-blk.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "check.h"
#include "vw/bus.h"
#include "vw/io.h"
#include "vw/layout.h"
#include "vw/memory.h"

using namespace vw;
namespace fs = std::filesystem;

namespace {

class FakeIrq : public IrqLines {
public:
    void set_irq(unsigned gsi, bool level) override {
        std::lock_guard lock(m_);
        if (gsi >= 24) { bad_ = true; return; }
        if (level && !level_[gsi]) ++edges_[gsi];
        level_[gsi] = level;
    }
    bool level(unsigned g) { std::lock_guard l(m_); return level_[g]; }
    int edges(unsigned g) { std::lock_guard l(m_); return edges_[g]; }
    // Edges since the previous call.
    int take(unsigned g) { std::lock_guard l(m_); int n = edges_[g] - taken_[g]; taken_[g] = edges_[g]; return n; }
    bool bad() { std::lock_guard l(m_); return bad_; }
private:
    std::mutex m_;
    bool level_[24]{}, bad_ = false;
    int edges_[24]{}, taken_[24]{};
};

class FakeSink : public CharSink {
public:
    void put(const uint8_t* d, size_t n) override {
        std::unique_lock l(m_);
        entered_ = true;
        cv_.notify_all();
        cv_.wait(l, [&] { return !blocked_; });
        s_.append(reinterpret_cast<const char*>(d), n);
        cv_.notify_all();
        if (throws_) throw std::runtime_error("sink");
    }
    bool wait_for(const std::string& want) {
        std::unique_lock l(m_);
        cv_.wait_for(l, std::chrono::seconds(10), [&] { return s_.size() >= want.size(); });
        return s_ == want;
    }
    void block(bool b) { std::lock_guard l(m_); blocked_ = b; entered_ = false; cv_.notify_all(); }
    bool wait_entered() {
        std::unique_lock l(m_);
        return cv_.wait_for(l, std::chrono::seconds(10), [&] { return entered_; });
    }
    void set_throws(bool t) { std::lock_guard l(m_); throws_ = t; }
    std::string text() { std::lock_guard l(m_); return s_; }
private:
    std::mutex m_;
    std::condition_variable cv_;
    std::string s_;
    bool blocked_ = false, entered_ = false, throws_ = false;
};

// ---------------------------------------------------------------- serial

constexpr unsigned kCom = layout::kGsiCom1;

struct SerialRig {
    FakeIrq irq;
    FakeSink sink;
    Bus bus;
    std::unique_ptr<Serial> uart = Serial::create(irq, sink);
    SerialRig() { uart->attach(bus); }
    uint8_t in(unsigned r) { return uint8_t(bus.pio_read(uint16_t(layout::kCom1 + r), 1)); }
    void out(unsigned r, unsigned v) { bus.pio_write(uint16_t(layout::kCom1 + r), 1, v); }
    void rx(const std::string& s) { uart->receive(reinterpret_cast<const uint8_t*>(s.data()), s.size()); }
};

void serial_linux_detection() {   // the steps of autoconfig() in Linux's 8250_port.c
    SerialRig s;
    s.out(1, 0);
    CHECK(s.in(1) == 0);
    s.out(1, 0x0F);
    CHECK((s.in(1) & 0x0F) == 0x0F);
    s.out(1, 0xFF);
    CHECK(s.in(1) == 0x0F);            // no UUE bit, so not an XScale
    s.out(1, 0);
    s.out(4, 0x10 | 0x0A);             // loopback, OUT2 | RTS
    CHECK((s.in(6) & 0xF0) == 0x90);
    s.out(4, 0);
    CHECK((s.in(6) & 0xF0) == 0xB0);
    s.out(3, 0xBF);
    s.out(2, 0);
    s.out(3, 0);
    s.out(2, 1);
    CHECK((s.in(2) >> 6) == 3);        // 16550A
    s.out(3, 0x80);
    CHECK(s.in(2) != 0);               // no EFR
    s.out(3, 0);
    s.out(2, 0x21);
    CHECK((s.in(2) >> 5) == 6);        // no 64-byte FIFO, so not a 16750
    s.out(2, 0);
    CHECK((s.in(2) >> 6) == 0);
}

void serial_registers() {
    SerialRig s;
    s.out(7, 0x5A);
    CHECK(s.in(7) == 0x5A);
    s.out(3, 0x83);
    s.out(0, 0x34);
    s.out(1, 0x12);
    CHECK(s.in(0) == 0x34 && s.in(1) == 0x12);
    CHECK(s.bus.pio_read(layout::kCom1, 2) == 0x1234);
    s.out(3, 0x03);
    CHECK(s.in(1) == 0 && s.in(3) == 0x03);
    CHECK(s.in(5) == 0x60);
    s.out(5, 0xFF);
    s.out(6, 0xFF);
    CHECK(s.in(5) == 0x60);
    s.out(4, 0xFF);
    CHECK(s.in(4) == 0x1F);
    CHECK(s.sink.text().empty());
}

void serial_output() {
    std::string want;
    SerialRig s;
    for (int i = 0; i < 5000; ++i) {
        CHECK(s.in(5) & 0x20);
        s.out(0, 'a' + i % 26);
        want += char('a' + i % 26);
    }
    CHECK(s.sink.wait_for(want));
    // A sink that throws must not end the writer.
    s.sink.set_throws(true);
    s.out(0, 'X');
    CHECK(s.sink.wait_for(want += 'X'));
    s.out(0, 'Y');
    CHECK(s.sink.wait_for(want += 'Y'));
    s.sink.set_throws(false);
    s.out(0, 'Z');
    s.uart.reset();                    // the destructor delivers what is left
    CHECK(s.sink.text() == want + 'Z');
}

void serial_blocked_sink() {
    SerialRig s;
    s.out(4, 0x08);
    s.out(1, 0x02);
    s.sink.block(true);
    std::string want = "!";
    s.out(0, '!');
    CHECK(s.sink.wait_entered());
    size_t n = 0;
    while ((s.in(5) & 0x20) && n < 1000000) {   // send in bursts of a FIFO, as Linux does
        for (int i = 0; i < 16; ++i, ++n) {
            s.out(0, 'a' + n % 26);
            want += char('a' + n % 26);
        }
    }
    CHECK(n >= 65536 && n < 1000000);  // bounded, and the vCPU never blocked
    CHECK(!s.irq.level(kCom));
    CHECK((s.in(2) & 0x0F) == 1);
    s.irq.take(kCom);
    s.sink.block(false);
    CHECK(s.sink.wait_for(want));      // nothing sent under THRE was lost
    CHECK(s.irq.take(kCom) == 1);      // THRE came back and interrupted
    CHECK((s.in(2) & 0x0F) == 2);
}

void serial_thre_interrupt() {
    SerialRig s;
    s.out(4, 0x08);
    s.out(1, 0x02);
    CHECK(s.irq.level(kCom) && s.irq.take(kCom) == 1);
    CHECK(s.in(2) == 0x02);            // reports and clears
    CHECK(!s.irq.level(kCom));
    CHECK(s.in(2) == 0x01);
    s.out(0, 'x');
    CHECK(s.irq.level(kCom) && s.irq.take(kCom) == 1);
    s.out(0, 'y');                     // each write makes a new edge
    CHECK(s.irq.level(kCom) && s.irq.take(kCom) == 1);
    CHECK(s.in(2) == 0x02 && s.in(2) == 0x01);
    s.out(1, 0x02);                    // no transition, no new interrupt
    CHECK(s.in(2) == 0x01);
    s.out(1, 0);
    s.out(1, 0x02);                    // Linux's THRE bug test needs this one
    CHECK(s.irq.take(kCom) == 1);
    CHECK(s.in(2) == 0x02);
    s.out(0, 'z');
    s.out(1, 0);
    CHECK(!s.irq.level(kCom) && s.in(2) == 0x01);
}

void serial_receive() {
    SerialRig s;
    s.out(2, 0x81);                    // FIFO on, trigger 8
    s.out(4, 0x08);
    s.out(1, 0x01);
    s.rx("abc");
    CHECK(s.irq.take(kCom) == 1);
    CHECK(s.in(2) == 0xCC);            // below trigger: character timeout
    CHECK(s.in(2) == 0xCC);            // not cleared by reading IIR
    s.rx("defgh");
    CHECK(s.in(2) == 0xC4);
    CHECK(s.in(5) == 0x61);
    CHECK(s.in(0) == 'a');
    CHECK(s.irq.level(kCom) && s.irq.take(kCom) == 1);   // more data: fresh edge
    std::string got;
    while (s.in(5) & 1) got += char(s.in(0));
    CHECK(got == "bcdefgh");
    CHECK(!s.irq.level(kCom) && s.in(2) == 0xC1 && s.in(5) == 0x60);

    // More than the FIFO holds waits in the host queue.
    std::string big;
    for (int i = 0; i < 1000; ++i) big += char('A' + i % 50);
    s.rx(big);
    got.clear();
    while (s.in(5) & 1) got += char(s.in(0));
    CHECK(got == big);

    // One byte per interrupt, without looping, must still drain everything.
    for (unsigned fcr : {0x00u, 0x01u, 0xC1u}) {
        s.out(2, fcr);
        s.irq.take(kCom);
        s.rx(big);
        got.clear();
        while (s.irq.take(kCom) > 0) got += char(s.in(0));
        CHECK(got == big);
    }

    // FIFO clear drops what the FIFO holds, not what is still on the line.
    s.out(2, 0x01);
    s.rx("0123456789abcdefREST");
    s.irq.take(kCom);
    s.out(2, 0x03);
    CHECK(s.irq.take(kCom) == 1);
    got.clear();
    while (s.in(5) & 1) got += char(s.in(0));
    CHECK(got == "REST");
}

void serial_priority_and_overrun() {
    SerialRig s;
    s.out(2, 0x01);
    s.out(4, 0x08);
    s.out(1, 0x0F);
    // Host queue bound: 64 KiB plus the FIFO, newest dropped, overrun reported.
    std::string flood(100000, 'q');
    flood[0] = 'F';
    s.rx(flood);
    s.out(4, 0x18);                    // loopback on and off: modem deltas
    s.out(4, 0x08);
    CHECK((s.in(2) & 0x0F) == 0x06);   // line status first
    CHECK(s.in(5) & 0x02);
    CHECK(!(s.in(5) & 0x02));
    CHECK((s.in(2) & 0x0F) == 0x04);   // then data
    size_t n = 0;
    CHECK(s.in(0) == 'F');
    for (++n; s.in(5) & 1; ++n) s.in(0);
    CHECK(n == 65536 + 16);
    CHECK((s.in(2) & 0x0F) == 0x02);   // then THRE
    CHECK((s.in(2) & 0x0F) == 0x00);   // then modem status
    CHECK((s.in(6) & 0x0F) != 0);
    CHECK((s.in(6) & 0x0F) == 0);
    CHECK((s.in(2) & 0x0F) == 0x01);
    CHECK(!s.irq.level(kCom));
}

void serial_loopback_and_out2() {
    SerialRig s;
    s.out(2, 0x01);
    s.out(1, 0x01);
    s.rx("k");
    CHECK(!s.irq.level(kCom));         // OUT2 off: line disconnected
    CHECK((s.in(2) & 0x0F) == 0x04);   // but the cause is visible to polling
    s.out(4, 0x08);
    CHECK(s.irq.level(kCom));
    CHECK(s.in(0) == 'k');

    s.out(4, 0x18);
    s.in(6);
    s.rx("host");                      // held back during loopback
    CHECK(!(s.in(5) & 1));
    for (int i = 0; i < 17; ++i) s.out(0, '0' + i);
    CHECK(!s.irq.level(kCom));
    CHECK((s.in(5) & 0x03) == 0x03);   // the 17th overran
    for (int i = 0; i < 16; ++i) CHECK(s.in(0) == '0' + i);
    s.out(4, 0x1C);                    // OUT1 -> RI rising: no TERI
    CHECK(s.in(6) == 0xC0);
    s.out(4, 0x1B);                    // RI falls, CTS and DSR rise
    CHECK(s.in(6) == (0xB0 | 0x07));
    s.out(4, 0x08);
    std::string got;
    while (s.in(5) & 1) got += char(s.in(0));
    CHECK(got == "host");
    s.uart.reset();
    CHECK(s.sink.text().empty());      // loopback output stays inside
}

void serial_threads() {
    SerialRig s;
    s.out(2, 0x81);
    s.out(4, 0x08);
    s.out(1, 0x03);
    constexpr int kThreads = 4, kEach = 10000;
    std::vector<std::thread> ts;
    for (int t = 0; t < kThreads; ++t)
        ts.emplace_back([&, t] {
            for (int i = 0; i < kEach; ++i) {   // 40000 bytes in all fit the queue
                uint8_t b = uint8_t(t << 6 | (i & 63));
                s.uart->receive(&b, 1);
            }
        });
    // Interrupt-driven guest: reads only after an edge, so a lost edge hangs it.
    int count[kThreads]{}, total = 0;
    bool ordered = true;
    std::string sent;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (total < kThreads * kEach && std::chrono::steady_clock::now() < deadline) {
        if (!s.irq.take(kCom)) {
            std::this_thread::yield();
            continue;
        }
        while (!(s.in(2) & 1)) {
            while (s.in(5) & 1) {
                uint8_t b = s.in(0);
                ordered &= (b & 63) == (count[b >> 6]++ & 63);
                ++total;
            }
            if (sent.size() < 20000) {
                s.out(0, 'o');
                sent += 'o';
            }
        }
    }
    for (auto& t : ts) t.join();
    CHECK(total == kThreads * kEach);
    CHECK(ordered);
    CHECK(s.sink.wait_for(sent));
}

void serial_fuzz() {
    std::mt19937 rng(1234);
    SerialRig s;
    std::atomic<bool> stop{false};
    std::thread t([&] {
        uint8_t buf[300]{};
        while (!stop) {
            s.uart->receive(buf, sizeof buf);
            std::this_thread::yield();
        }
    });
    for (int i = 0; i < 200000; ++i) {
        unsigned r = rng() % 8, size = 1u << (rng() % 3);
        if (rng() % 2) s.bus.pio_read(uint16_t(layout::kCom1 + r), size);
        else s.bus.pio_write(uint16_t(layout::kCom1 + r), size, rng());
    }
    stop = true;
    t.join();
    // Still a working UART afterwards.
    s.out(3, 0x03);
    s.out(4, 0x08);
    s.out(1, 0);
    s.out(2, 0x03);
    while (s.in(5) & 1) s.in(0);
    s.rx("z");
    CHECK(s.in(0) == 'z');
    CHECK(!s.irq.bad());
}

// ---------------------------------------------------------------- virtio

constexpr unsigned kVio = layout::kGsiVirtio;
constexpr uint64_t kRam = 16ull << 20;
constexpr uint64_t kSectors = 256;

struct TempImage {
    fs::path path;
    std::string utf8;
    std::vector<uint8_t> content;
    explicit TempImage(const std::u8string& name, size_t size = kSectors * 512) {
        fs::create_directories("build/tmp");
        path = fs::path(u8"build/tmp") / name;
        auto u = path.u8string();
        utf8.assign(u.begin(), u.end());
        std::mt19937 rng(7);
        content.resize(size);
        for (auto& b : content) b = uint8_t(rng());
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<char*>(content.data()), std::streamsize(size));
    }
    ~TempImage() {
        std::error_code e;
        fs::remove(path, e);
        if (e) std::printf("could not delete a temporary image\n");
    }
    std::vector<uint8_t> on_disk() const {
        std::ifstream f(path, std::ios::binary);
        return {std::istreambuf_iterator<char>(f), {}};
    }
};

struct D { uint64_t addr; uint32_t len; uint16_t flags, next; };
constexpr uint16_t NEXT = 1, WRITE = 2, INDIRECT = 4;

struct Rig {   // device plus a minimal driver
    static constexpr uint64_t kDesc = 0x10000, kAvail = 0x12000, kUsed = 0x13000,
                              kHdr = 0x14000, kStat = 0x15000, kBuf = 0x100000;
    GuestMemory mem{kRam};
    FakeIrq irq;
    Bus bus;
    std::unique_ptr<VirtioBlk> dev;
    uint32_t num = 256;
    uint16_t avail_idx = 0;

    explicit Rig(const TempImage& img, bool ro = false) {
        dev = VirtioBlk::create(mem, irq, img.utf8, ro);
        dev->attach(bus);
    }
    uint32_t rd(uint64_t o) { return uint32_t(bus.mmio_read(layout::kVirtioBlkBase + o, 4)); }
    void wr(uint64_t o, uint32_t v) { bus.mmio_write(layout::kVirtioBlkBase + o, 4, v); }
    uint64_t offered() {
        wr(0x14, 0);
        uint64_t f = rd(0x10);
        wr(0x14, 1);
        return f | uint64_t(rd(0x10)) << 32;
    }
    bool negotiate(uint64_t f) {
        wr(0x70, 0);
        wr(0x70, 1);
        wr(0x70, 3);
        wr(0x24, 0);
        wr(0x20, uint32_t(f));
        wr(0x24, 1);
        wr(0x20, uint32_t(f >> 32));
        wr(0x70, 11);
        return rd(0x70) & 8;
    }
    void set_queue(uint32_t n, uint64_t d, uint64_t a, uint64_t u) {
        wr(0x30, 0);
        wr(0x38, n);
        wr(0x80, uint32_t(d)); wr(0x84, uint32_t(d >> 32));
        wr(0x90, uint32_t(a)); wr(0x94, uint32_t(a >> 32));
        wr(0xA0, uint32_t(u)); wr(0xA4, uint32_t(u >> 32));
        wr(0x44, 1);
    }
    void init(uint32_t n = 256) {
        num = n;
        avail_idx = 0;
        std::memset(mem.translate(kDesc, 0x8000), 0, 0x8000);
        CHECK(negotiate(1ull << 32));
        set_queue(n, kDesc, kAvail, kUsed);
        CHECK(rd(0x44) == 1);
        wr(0x70, 15);
        CHECK(rd(0x70) == 15);
        irq.take(kVio);
    }
    void desc(unsigned i, uint64_t addr, uint32_t len, unsigned flags = 0, unsigned next = 0) {
        mem.store(kDesc + 16 * i, D{addr, len, uint16_t(flags), uint16_t(next)});
    }
    void header(uint32_t type, uint64_t sector, uint64_t at = kHdr) {
        mem.store(at, type);
        mem.store(at + 4, uint32_t(0));
        mem.store(at + 8, sector);
    }
    void push(uint16_t head) {
        mem.store(kAvail + 4 + 2 * (avail_idx % num), head);
        mem.store(kAvail + 2, ++avail_idx);
    }
    void kick() { wr(0x50, 0); }
    uint16_t used_idx() { uint16_t v = 0; mem.load(kUsed + 2, v); return v; }
    uint32_t used_id(unsigned i) { uint32_t v = 0; mem.load(kUsed + 4 + 8 * (i % num), v); return v; }
    uint32_t used_len(unsigned i) { uint32_t v = 0; mem.load(kUsed + 8 + 8 * (i % num), v); return v; }
    uint8_t stat() { uint8_t v = 0; mem.load(kStat, v); return v; }
    void clear_stat() { mem.store(kStat, uint8_t(0xEE)); }
    void ack() { wr(0x64, rd(0x60)); }
    bool broken() { return rd(0x70) & 0x40; }

    // Header, one data buffer, status. Returns the status byte, 0xEE if untouched.
    uint8_t request(uint32_t type, uint64_t sector, uint32_t len, bool device_writes, uint64_t buf = kBuf) {
        header(type, sector);
        clear_stat();
        desc(0, kHdr, 16, NEXT, 1);
        desc(1, buf, len, NEXT | (device_writes ? WRITE : 0), 2);
        desc(2, kStat, 1, WRITE);
        push(0);
        kick();
        return stat();
    }
};

void virtio_identity() {
    TempImage img(u8"vw_io_id.img");
    CHECK(Rig(img, true).offered() & (1u << 5));        // RO, closed again before the next open
    Rig r(img);
    CHECK(r.rd(0) == 0x74726976 && r.rd(4) == 2 && r.rd(8) == 2);
    CHECK(r.offered() == ((1ull << 32) | (1u << 9) | (1u << 6) | (1u << 2) | (1u << 1)));
    r.wr(0x14, 2);
    CHECK(r.rd(0x10) == 0);
    r.wr(0x30, 0);
    CHECK(r.rd(0x34) == 256);
    r.wr(0x30, 1);
    CHECK(r.rd(0x34) == 0 && r.rd(0x44) == 0);
    CHECK(r.bus.mmio_read(layout::kVirtioBlkBase + 0x100, 8) == kSectors);
    CHECK(r.rd(0x100) == kSectors && r.rd(0x104) == 0);
    CHECK(r.rd(0x10C) == 126 && r.rd(0x114) == 512);
    CHECK(r.bus.mmio_read(layout::kVirtioBlkBase + 0x101, 1) == (kSectors >> 8));
    CHECK(r.rd(0xFC) == 0);
    CHECK(r.bus.mmio_read(layout::kVirtioBlkBase + 0xFFF, 1) == 0);
    r.wr(0x100, 0xFFFFFFFF);
    CHECK(r.rd(0x100) == kSectors);
    CHECK(r.bus.mmio_read(layout::kVirtioBlkBase + 1, 2) == 0);
}

void virtio_negotiation() {
    TempImage img(u8"vw_io_neg.img");
    Rig r(img);
    CHECK(!r.negotiate(1u << 9));                       // no VERSION_1
    r.wr(0x70, 15);
    CHECK(!(r.rd(0x70) & 4));                           // so no DRIVER_OK either
    CHECK(!r.negotiate((1ull << 32) | (1u << 28)));     // not offered
    CHECK(!r.negotiate((1ull << 32) | (1u << 5)));      // RO not offered here
    CHECK(r.negotiate(r.offered()));
    r.wr(0x24, 1);
    r.wr(0x20, 0);                                      // too late to change
    r.wr(0x70, 15);
    CHECK(r.rd(0x70) == 15);
    r.wr(0x70, 1);                                      // bits cannot be cleared...
    CHECK(r.rd(0x70) == 15);
    r.wr(0x70, 0);                                      // ...except by reset
    CHECK(r.rd(0x70) == 0);
    r.init();
    CHECK(r.request(0, 0, 512, true) == 0);
    CHECK(r.irq.level(kVio) && r.rd(0x60) == 1);
    r.wr(0x70, 0);
    CHECK(!r.irq.level(kVio) && r.rd(0x60) == 0 && r.rd(0x44) == 0 && r.rd(0x70) == 0);
    r.init();                                           // usable again after reset
    CHECK(r.request(0, 0, 512, true) == 0 && r.used_idx() == 1);
}

void virtio_round_trip() {
    TempImage img(u8"vw_io_r\u00fc\u4e16.img");         // non-ASCII path
    {
        Rig r(img);
        r.init(8);
        std::vector<uint8_t> expect = img.content;
        std::mt19937 rng(99);
        for (int i = 0; i < 300; ++i) {                 // wraps an 8-entry ring many times
            uint32_t n = 1 + rng() % 16;
            uint64_t sector = rng() % (kSectors - n + 1);
            uint32_t len = n * 512;
            uint8_t* buf = r.mem.translate(Rig::kBuf, len);
            if (rng() % 2) {
                for (uint32_t k = 0; k < len; ++k) buf[k] = uint8_t(rng());
                std::memcpy(expect.data() + sector * 512, buf, len);
                CHECK(r.request(1, sector, len, false) == 0);
                CHECK(r.used_len(i) == 1);
            } else {
                std::memset(buf, 0, len);
                CHECK(r.request(0, sector, len, true) == 0);
                CHECK(!std::memcmp(buf, expect.data() + sector * 512, len));
                CHECK(r.used_len(i) == len + 1);
            }
            CHECK(r.used_idx() == uint16_t(i + 1) && r.used_id(i) == 0);
        }
        r.header(4, 0);
        r.clear_stat();
        r.desc(0, Rig::kHdr, 16, NEXT, 1);
        r.desc(1, Rig::kStat, 1, WRITE);
        r.push(0);
        r.kick();
        CHECK(r.stat() == 0);
        CHECK(img.on_disk() == expect);                 // visible while still open

        std::memset(r.mem.translate(Rig::kBuf, 64), 0xAA, 64);
        CHECK(r.request(8, 0, 20, true) == 0);
        CHECK(!std::strcmp(reinterpret_cast<char*>(r.mem.translate(Rig::kBuf, 20)), "virtual-will-disk0"));
        CHECK(*r.mem.translate(Rig::kBuf + 20, 1) == 0xAA);
        CHECK(r.request(77, 0, 512, true) == 2);        // unsupported
        CHECK(!r.broken());
        img.content = expect;
    }
    CHECK(img.on_disk() == img.content);
}

void virtio_framing() {   // VERSION_1 lets the driver split things anywhere
    TempImage img(u8"vw_io_frame.img");
    Rig r(img);
    r.init();
    r.header(0, 3);
    r.clear_stat();
    r.desc(5, Rig::kHdr, 7, NEXT, 9);
    r.desc(9, Rig::kHdr + 7, 9, NEXT, 200);
    r.desc(200, Rig::kBuf, 100, NEXT | WRITE, 1);
    r.desc(1, 0, 0, NEXT | WRITE, 2);                   // empty descriptor
    r.desc(2, Rig::kBuf + 0x5000, 412 + 512, NEXT | WRITE, 3);
    r.desc(3, Rig::kStat, 1, WRITE);
    r.push(5);
    r.kick();
    CHECK(r.stat() == 0 && r.used_id(0) == 5 && r.used_len(0) == 1025);
    CHECK(!std::memcmp(r.mem.translate(Rig::kBuf, 100), &img.content[3 * 512], 100));
    CHECK(!std::memcmp(r.mem.translate(Rig::kBuf + 0x5000, 924), &img.content[3 * 512 + 100], 924));

    // Status in the same descriptor as the data.
    r.header(0, 7);
    r.desc(0, Rig::kHdr, 16, NEXT, 1);
    r.desc(1, Rig::kBuf, 513, WRITE);
    *r.mem.translate(Rig::kBuf + 512, 1) = 0xEE;
    r.push(0);
    r.kick();
    CHECK(*r.mem.translate(Rig::kBuf + 512, 1) == 0);
    CHECK(!std::memcmp(r.mem.translate(Rig::kBuf, 512), &img.content[7 * 512], 512));
}

void virtio_interrupts() {
    TempImage img(u8"vw_io_irq.img");
    Rig r(img);
    r.init();
    CHECK(r.request(0, 0, 512, true) == 0);
    CHECK(r.irq.level(kVio) && r.irq.take(kVio) == 1);
    CHECK(r.rd(0x60) == 1);
    r.wr(0x64, 1);
    CHECK(!r.irq.level(kVio) && r.rd(0x60) == 0);

    // Completion between the driver's read and its acknowledgement.
    r.request(0, 0, 512, true);
    CHECK(r.irq.take(kVio) == 1);
    uint32_t seen = r.rd(0x60);
    r.request(0, 1, 512, true);
    r.wr(0x64, seen);
    CHECK(r.irq.level(kVio) && r.irq.take(kVio) == 1);  // fresh edge
    CHECK(r.rd(0x60) == 1);
    r.ack();
    CHECK(!r.irq.level(kVio) && r.irq.take(kVio) == 0);

    // A driver that acknowledges blindly still ends up quiet.
    r.request(0, 0, 512, true);
    r.wr(0x64, 3);
    r.wr(0x64, 3);
    CHECK(!r.irq.level(kVio));
    r.irq.take(kVio);

    r.mem.store(Rig::kAvail, uint16_t(1));              // NO_INTERRUPT
    uint16_t before = r.used_idx();
    CHECK(r.request(0, 0, 512, true) == 0 && r.used_idx() == uint16_t(before + 1));
    CHECK(r.irq.take(kVio) == 0 && r.rd(0x60) == 0);
    r.mem.store(Rig::kAvail, uint16_t(0));

    // Several requests under one notify.
    r.push(0);
    r.push(0);
    r.push(0);
    r.kick();
    CHECK(r.used_idx() == uint16_t(before + 4) && r.irq.take(kVio) == 1);
}

void virtio_read_only() {
    TempImage img(u8"vw_io_ro.img");
    Rig r(img, true);
    r.init();
    CHECK(r.request(1, 0, 512, false) == 1);
    CHECK(r.request(0, 0, 512, true) == 0);
    CHECK(!std::memcmp(r.mem.translate(Rig::kBuf, 512), img.content.data(), 512));
    CHECK(r.request(4, 0, 512, false) == 0);
    CHECK(img.on_disk() == img.content);
}

void virtio_open_errors() {
    FakeIrq irq;
    GuestMemory mem(kRam);
    auto open = [&](const std::string& p, bool ro = false) { return VirtioBlk::create(mem, irq, p, ro); };
    CHECK_THROWS(open("build/tmp/vw_io_does_not_exist.img"));
    CHECK_THROWS(open(""));
    CHECK_THROWS(open("build/tmp"));
    CHECK_THROWS(open("NUL"));
    CHECK_THROWS(open("bad\xFFutf8"));
    TempImage empty(u8"vw_io_empty.img", 0), odd(u8"vw_io_odd.img", 513), ok(u8"vw_io_ok.img", 512);
    CHECK_THROWS(open(empty.utf8));
    CHECK_THROWS(open(odd.utf8));
    CHECK_THROWS(open(ok.utf8 + std::string("\0x", 2)));
    auto a = open(ok.utf8);
    CHECK_THROWS(open(ok.utf8));                        // writes are not shared
    CHECK_THROWS(open(ok.utf8, true));
    a.reset();
    auto b = open(ok.utf8, true);
    auto c = open(ok.utf8, true);                       // readers can share
    CHECK(b && c);
}

void virtio_bad_requests() {   // well-formed chains: an error status, device keeps going
    TempImage img(u8"vw_io_bad.img");
    Rig r(img);
    r.init();
    auto rejects = [&](uint32_t type, uint64_t sector, uint32_t len, bool w, uint64_t buf = Rig::kBuf) {
        uint16_t before = r.used_idx();
        uint8_t s = r.request(type, sector, len, w, buf);
        return s == 1 && r.used_idx() == uint16_t(before + 1) && !r.broken();
    };
    for (uint32_t type : {0u, 1u}) {
        bool w = type == 0;
        CHECK(rejects(type, kSectors, 512, w));
        CHECK(rejects(type, kSectors - 1, 1024, w));
        CHECK(rejects(type, ~0ull, 512, w));
        CHECK(rejects(type, ~0ull / 512 + 1, 512, w));  // sector * 512 wraps to 0
        CHECK(rejects(type, 1ull << 55, 512, w));
        CHECK(rejects(type, 0, 100, w));
        CHECK(rejects(type, 0, 0, w));
        CHECK(rejects(type, 0, 0xFFFFFE00u, w));
        CHECK(rejects(type, 0, 512, !w));               // wrong direction
        CHECK(rejects(type, 0, 512, w, kRam));
        CHECK(rejects(type, 0, 512, w, kRam - 256));
        CHECK(rejects(type, 0, 512, w, ~0ull - 100));
        CHECK(rejects(type, 0, 512, w, 0xD0000000));
    }
    // One bad segment: the good one before it must not reach the disk.
    r.header(1, 0);
    r.clear_stat();
    r.desc(0, Rig::kHdr, 16, NEXT, 1);
    r.desc(1, Rig::kBuf, 512, NEXT, 2);
    r.desc(2, kRam + 4096, 512, NEXT, 3);
    r.desc(3, Rig::kStat, 1, WRITE);
    r.push(0);
    r.kick();
    CHECK(r.stat() == 1);
    // Short header, and a header outside RAM.
    for (D h : {D{Rig::kHdr, 8, NEXT, 1}, D{kRam - 8, 16, NEXT, 1}, D{~0ull - 7, 16, NEXT, 1}}) {
        r.clear_stat();
        r.mem.store(Rig::kDesc, h);
        r.desc(1, Rig::kStat, 1, WRITE);
        r.push(0);
        r.kick();
        CHECK(r.stat() == 1);
    }
    CHECK(rejects(8, 0, 0, true));                      // GET_ID without a buffer
    CHECK(!r.broken());
    CHECK(img.on_disk() == img.content);
    CHECK(r.request(0, 0, 512, true) == 0);
}

void virtio_broken_rings() {   // malformed structure: DEVICE_NEEDS_RESET
    TempImage img(u8"vw_io_ring.img");
    Rig r(img);
    auto breaks = [&](const std::function<void()>& setup, uint32_t n = 256) {
        r.init(n);
        r.header(0, 0);
        r.clear_stat();
        setup();
        r.kick();
        bool ok = r.broken() && r.used_idx() == 0 && (r.rd(0x60) & 2) && r.irq.take(kVio) == 1;
        r.kick();                                       // stays stopped
        return ok && r.used_idx() == 0;
    };
    const uint64_t H = Rig::kHdr, B = Rig::kBuf, S = Rig::kStat;
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 0); r.push(0); }));                 // self loop
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 1); r.desc(1, B, 512, NEXT | WRITE, 2);
                       r.desc(2, B, 512, NEXT | WRITE, 1); r.push(0); }));        // longer loop
    CHECK(breaks([&] { r.push(256); }));
    CHECK(breaks([&] { r.push(0xFFFF); }));
    CHECK(breaks([&] { r.push(8); }, 8));                                         // beyond a small queue
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 256); r.push(0); }));
    CHECK(breaks([&] { r.mem.store(Rig::kAvail + 2, uint16_t(257)); }));          // index too far ahead
    CHECK(breaks([&] { r.mem.store(Rig::kAvail + 2, uint16_t(0xFFFF)); }));
    CHECK(breaks([&] { r.desc(0, H, 16); r.push(0); }));                          // no status buffer
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 1); r.desc(1, S, 0, WRITE); r.push(0); }));
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 1); r.desc(1, kRam, 1, WRITE); r.push(0); }));
    CHECK(breaks([&] { r.desc(0, H, 16, NEXT, 1); r.desc(1, ~0ull, 5, WRITE); r.push(0); }));
    CHECK(breaks([&] { r.desc(0, S, 1, NEXT | WRITE, 1); r.desc(1, H, 16); r.push(0); }));  // order
    CHECK(breaks([&] { r.desc(0, H, 16, INDIRECT); r.push(0); }));

    // Good requests before the bad one still complete.
    r.init();
    r.header(0, 0);
    r.desc(0, H, 16, NEXT, 1);
    r.desc(1, B, 512, NEXT | WRITE, 2);
    r.desc(2, S, 1, WRITE);
    r.push(0);
    r.push(999);
    r.kick();
    CHECK(r.used_idx() == 1 && r.broken() && r.rd(0x60) == 3);

    // The longest legal chain works.
    r.init(8);
    r.header(0, 0);
    r.clear_stat();
    r.desc(0, H, 16, NEXT, 1);
    for (unsigned i = 1; i < 7; ++i) r.desc(i, B + i * 0x1000, 512, NEXT | WRITE, i + 1);
    r.desc(7, S, 1, WRITE);
    r.push(0);
    r.kick();
    CHECK(r.stat() == 0 && !r.broken());
    CHECK(!std::memcmp(r.mem.translate(B + 0x6000, 512), &img.content[5 * 512], 512));

    // Queue configuration the device must refuse.
    struct Q { uint32_t n; uint64_t d, a, u; };
    const uint64_t Dt = Rig::kDesc, A = Rig::kAvail, U = Rig::kUsed;
    for (Q q : {Q{0, Dt, A, U}, Q{3, Dt, A, U}, Q{512, Dt, A, U}, Q{0x80000000u, Dt, A, U},
                Q{256, Dt + 8, A, U}, Q{256, Dt, A + 1, U}, Q{256, Dt, A, U + 2},
                Q{256, kRam, A, U}, Q{256, kRam - 16, A, U}, Q{256, Dt, kRam - 2, U},
                Q{256, Dt, A, kRam - 4}, Q{256, ~0xFull, A, U}, Q{256, Dt, ~1ull, U},
                Q{256, Dt, A, ~3ull}, Q{256, Dt, A, 1ull << 40}}) {
        r.negotiate(1ull << 32);
        r.set_queue(q.n, q.d, q.a, q.u);
        CHECK(r.rd(0x44) == 0 && r.broken());
        r.irq.take(kVio);
        r.wr(0x70, 15);
        CHECK(r.irq.take(kVio) == 1);                   // reported once DRIVER_OK allows it
        r.kick();
    }

    // Notify too early, or for a queue that does not exist.
    r.wr(0x70, 0);
    r.kick();
    r.wr(0x44, 1);
    CHECK(r.rd(0x44) == 0);
    r.negotiate(1ull << 32);
    r.kick();
    r.wr(0x70, 15);
    r.kick();
    CHECK(r.rd(0x70) == 15);
    r.init();
    r.push(0);
    r.wr(0x50, 1);
    r.wr(0x50, 0xFFFF0000);
    CHECK(r.used_idx() == 0 && !r.broken());
    // A live queue cannot be moved.
    r.wr(0x80, uint32_t(kRam));
    r.wr(0x38, 3);
    r.header(0, 0);
    r.desc(0, H, 16, NEXT, 1);
    r.desc(1, B, 512, NEXT | WRITE, 2);
    r.desc(2, S, 1, WRITE);
    r.kick();
    CHECK(r.used_idx() == 1 && !r.broken());
}

void virtio_self_modifying() {   // reads that land on the rings and descriptors
    TempImage img(u8"vw_io_self.img");
    Rig r(img);
    for (uint64_t target : {Rig::kAvail, Rig::kUsed, Rig::kDesc, Rig::kHdr}) {
        r.init();
        r.header(0, 0);
        r.desc(0, Rig::kHdr, 16, NEXT, 1);
        r.desc(1, target, 4096, NEXT | WRITE, 2);
        r.desc(2, Rig::kStat, 1, WRITE);
        r.push(0);
        r.kick();                                       // must return
        CHECK(r.stat() == 0 && r.used_idx() == 1);
        r.kick();
    }
    CHECK(img.on_disk() == img.content);
}

void virtio_fuzz() {
    std::mt19937_64 rng(0xC0FFEE);
    TempImage rw(u8"vw_io_fuzz.img"), ro(u8"vw_io_fuzz_ro.img");
    int completed = 0, broken = 0;
    for (bool read_only : {false, true}) {
        Rig r(read_only ? ro : rw, read_only);
        auto odd_addr = [&]() -> uint64_t {
            switch (rng() % 8) {
            case 0: return rng();
            case 1: return kRam - rng() % 1024;
            case 2: return ~0ull - rng() % 1024;
            case 3: return Rig::kDesc + rng() % 0x6000;
            default: return Rig::kBuf + rng() % 0x10000;
            }
        };
        auto odd_len = [&]() -> uint32_t {
            switch (rng() % 8) {
            case 0: return uint32_t(rng());
            case 1: return 0;
            case 2: return uint32_t(rng() % 1024);
            default: return uint32_t(512 * (1 + rng() % 8));
            }
        };
        for (int i = 0; i < 15000; ++i) {
            uint32_t n = 1u << (rng() % 9);
            r.num = n;
            r.avail_idx = 0;
            std::memset(r.mem.translate(Rig::kDesc, 0x6000), 0, 0x6000);
            r.negotiate(1ull << 32);
            if (rng() % 16 == 0) r.set_queue(uint32_t(rng() % 600), odd_addr(), odd_addr(), odd_addr());
            else r.set_queue(n, Rig::kDesc, Rig::kAvail, Rig::kUsed);
            r.wr(0x70, 15);
            for (int q = 0; q < 4; ++q) {
                static constexpr uint32_t kTypes[] = {0, 0, 1, 1, 4, 8, 2, 0xFFFFFFFF};
                r.header(kTypes[rng() % 8], rng() % 8 ? rng() % (kSectors + 8) : rng(), Rig::kHdr + 16 * q);
                unsigned head = unsigned(rng() % n), at = head;
                unsigned len = 1 + unsigned(rng() % 6);
                for (unsigned k = 0; k <= len; ++k) {
                    unsigned next = rng() % 32 ? (at + 1) % n : unsigned(rng());
                    unsigned flags = (k < len ? NEXT : 0) | (k && (k == len || rng() % 2) ? WRITE : 0);
                    if (rng() % 64 == 0) flags = unsigned(rng());
                    if (k == 0 && rng() % 16) r.desc(at, Rig::kHdr + 16 * q, 16, flags, next);
                    else if (k == len && rng() % 16) r.desc(at, Rig::kStat, 1, flags, next);
                    else r.desc(at, odd_addr(), odd_len(), flags, next);
                    at = next % n;
                }
                r.push(uint16_t(rng() % 32 ? head : rng()));
                if (rng() % 64 == 0) r.mem.store(Rig::kAvail + 2, uint16_t(rng()));
                if (rng() % 2) r.kick();
                if (rng() % 4 == 0) r.ack();
            }
            r.kick();
            broken += r.broken();
            completed += r.used_idx() != 0;
            // Arbitrary register traffic, any offset and width.
            for (int k = 0; k < 8; ++k) {
                uint64_t gpa = layout::kVirtioBlkBase + (rng() % 4 ? (rng() % 0x48) * 4 : rng() % 0x1000);
                unsigned size = 1u << (rng() % 4);
                if (rng() % 2) r.bus.mmio_read(gpa, size);
                else r.bus.mmio_write(gpa, size, rng() % 2 ? rng() % 16 : rng());
            }
        }
        r.init();                                       // recovers after a reset
        CHECK(r.request(0, 0, 512, true) == 0);
        CHECK(!r.irq.bad());
    }
    CHECK(completed > 1000 && broken > 1000);           // both kinds of path were reached
    CHECK(fs::file_size(rw.path) == rw.content.size());
    CHECK(rw.on_disk() != rw.content);                  // writes really happened
    CHECK(ro.on_disk() == ro.content);
}

// ---------------------------------------------------------------- virtio-net

constexpr unsigned kNetGsi = layout::kGsiVirtioNet;

class FakeWire : public FrameSink {
public:
    void transmit(const uint8_t* f, size_t n) override {
        std::lock_guard l(m_);
        frames_.emplace_back(f, f + n);
    }
    std::vector<std::vector<uint8_t>> take() { std::lock_guard l(m_); return std::exchange(frames_, {}); }
private:
    std::mutex m_;
    std::vector<std::vector<uint8_t>> frames_;
};

struct NetRig {
    // Queue q has its rings at kRings + q * 0x8000 and buffers of 2 KiB from kBufs.
    static constexpr uint64_t kRings = 0x10000, kBufs = 0x100000;
    GuestMemory mem{kRam};
    FakeIrq irq;
    FakeWire wire;
    Bus bus;
    std::unique_ptr<VirtioNet> dev = VirtioNet::create(mem, irq, wire);
    uint16_t idx[2]{};
    uint32_t num = 64;

    NetRig() { dev->attach(bus); }
    static uint64_t ring(int q) { return kRings + unsigned(q) * 0x8000; }
    uint32_t rd(uint64_t o) { return uint32_t(bus.mmio_read(layout::kVirtioNetBase + o, 4)); }
    void wr(uint64_t o, uint32_t v) { bus.mmio_write(layout::kVirtioNetBase + o, 4, v); }
    void init(uint32_t n = 64) {
        num = n;
        idx[0] = idx[1] = 0;
        std::memset(mem.translate(kRings, 0x10000), 0, 0x10000);
        wr(0x70, 0); wr(0x70, 3);
        wr(0x24, 0); wr(0x20, 1u << 5);
        wr(0x24, 1); wr(0x20, 1);
        wr(0x70, 11);
        for (int q : {0, 1}) {
            wr(0x30, uint32_t(q)); wr(0x38, n);
            wr(0x80, uint32_t(ring(q)));
            wr(0x90, uint32_t(ring(q) + 0x2000));
            wr(0xA0, uint32_t(ring(q) + 0x4000));
            wr(0x44, 1);
        }
        wr(0x70, 15);
        CHECK(rd(0x70) == 15);
        irq.take(kNetGsi);
    }
    void desc(int q, unsigned i, uint64_t a, uint32_t len, unsigned flags = 0, unsigned next = 0) {
        mem.store(ring(q) + 16 * i, D{a, len, uint16_t(flags), uint16_t(next)});
    }
    void push(int q, unsigned head) {
        mem.store(ring(q) + 0x2004 + 2 * (idx[q] % num), uint16_t(head));
        mem.store(ring(q) + 0x2002, ++idx[q]);
    }
    void kick(int q) { wr(0x50, uint32_t(q)); }
    uint16_t used(int q) { uint16_t v = 0; mem.load(ring(q) + 0x4002, v); return v; }
    uint32_t used_len(int q, unsigned i) { uint32_t v = 0; mem.load(ring(q) + 0x4008 + 8 * (i % num), v); return v; }
    void ack() { wr(0x64, rd(0x60)); }
    bool broken() { return rd(0x70) & 0x40; }
    void give_rx(unsigned i, uint32_t len = 2048) {
        desc(0, i, kBufs + 2048 * i, len, WRITE);
        push(0, i);
    }
    void send(const std::vector<uint8_t>& f) {
        const uint64_t at = kBufs + 0x80000;
        std::memset(mem.translate(at, 12), 0, 12);
        mem.write(at + 12, f.data(), f.size());
        desc(1, 0, at, uint32_t(12 + f.size()));
        push(1, 0);
        kick(1);
    }
};

std::vector<uint8_t> make_frame(size_t n, unsigned seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> f(n);
    for (auto& b : f) b = uint8_t(rng());
    return f;
}

void net_identity() {
    NetRig r;
    CHECK(r.rd(0) == 0x74726976 && r.rd(4) == 2 && r.rd(8) == 1);
    r.wr(0x14, 0);
    CHECK(r.rd(0x10) == 1u << 5);
    r.wr(0x14, 1);
    CHECK(r.rd(0x10) == 1);
    CHECK((r.rd(0x100) & 3) == 2);                      // unicast, locally administered
    for (uint32_t q : {0u, 1u, 2u}) {
        r.wr(0x30, q);
        CHECK(r.rd(0x34) == (q < 2 ? 256u : 0u));
    }
}

void net_transmit() {
    NetRig r;
    r.init();
    for (size_t n : {14, 60, 1514}) {
        auto f = make_frame(n, unsigned(n));
        r.send(f);
        auto got = r.wire.take();
        CHECK(got.size() == 1 && got[0] == f);
        CHECK(r.irq.take(kNetGsi) == 1);
        r.ack();
    }
    for (size_t n : {0, 13, 1515, 1900}) {              // impossible frames: completed, not sent
        const uint16_t before = r.used(1);
        r.send(make_frame(n, 1));
        CHECK(r.wire.take().empty() && r.used(1) == uint16_t(before + 1) && !r.broken());
    }
    // Header and frame split across odd boundaries.
    auto f = make_frame(200, 5);
    const uint64_t a = NetRig::kBufs;
    std::memset(r.mem.translate(a, 12), 0, 12);
    r.mem.write(a + 12, f.data(), 3);
    r.mem.write(a + 0x1000, f.data() + 3, 197);
    r.desc(1, 0, a, 7, NEXT, 1);
    r.desc(1, 1, a + 7, 8, NEXT, 2);
    r.desc(1, 2, a + 0x1000, 197);
    r.push(1, 0);
    r.kick(1);
    auto got = r.wire.take();
    CHECK(got.size() == 1 && got[0] == f);
    // Outside RAM: dropped, not sent.
    r.desc(1, 0, kRam - 20, 100);
    r.push(1, 0);
    r.kick(1);
    CHECK(r.wire.take().empty() && !r.broken());
}

void net_receive() {
    NetRig r;
    auto f = make_frame(1514, 3);
    r.dev->receive(f.data(), f.size());                 // driver not ready: dropped
    r.init();
    r.give_rx(0);
    r.kick(0);
    CHECK(r.used(0) == 0);
    r.dev->receive(f.data(), f.size());
    CHECK(r.used(0) == 1 && r.used_len(0, 0) == 1526 && r.irq.take(kNetGsi) == 1);
    const uint8_t* p = r.mem.translate(NetRig::kBufs, 1526);
    CHECK(p[0] == 0 && p[1] == 0 && p[10] == 1 && p[11] == 0 && !std::memcmp(p + 12, f.data(), 1514));
    r.ack();
    r.dev->receive(f.data(), 13);                       // impossible sizes
    std::vector<uint8_t> big(1515);
    r.dev->receive(big.data(), big.size());
    // Frames wait, in order, until buffers arrive; the wait is bounded.
    for (unsigned i = 0; i < 1100; ++i) {
        auto g = make_frame(60, i);
        r.dev->receive(g.data(), g.size());
    }
    CHECK(r.used(0) == 1);
    unsigned got = 0;
    for (unsigned round = 0; round < 40; ++round) {
        for (unsigned i = 0; i < 32; ++i) r.give_rx(i);
        r.kick(0);
        while (got + 1 < r.used(0)) {
            auto want = make_frame(60, got);
            CHECK(!std::memcmp(r.mem.translate(NetRig::kBufs + 2048 * (got % 32) + 12, 60), want.data(), 60));
            ++got;
        }
    }
    CHECK(got == 1024);
    // Buffers too small for the frame, or outside RAM, are the driver's fault.
    r.init();
    r.give_rx(0, 100);
    r.dev->receive(f.data(), f.size());
    CHECK(r.broken() && r.used(0) == 0);
    r.init();
    r.desc(0, 0, kRam - 100, 2048, WRITE);
    r.push(0, 0);
    r.dev->receive(f.data(), f.size());
    CHECK(r.broken());
    r.init();
    CHECK(!r.broken());
}

void net_threads() {   // both directions at once, as with a real guest and network
    NetRig r;
    r.init(256);
    constexpr unsigned kFrames = 20000;
    std::atomic<bool> done{false};
    std::thread network([&] {
        for (unsigned i = 0; i < kFrames; ++i) {
            uint8_t f[60] = {};
            std::memcpy(f + 14, &i, 4);
            r.dev->receive(f, sizeof f);
            if (i % 64 == 0) std::this_thread::yield();
        }
        done = true;
    });
    for (unsigned i = 0; i < 128; ++i) r.give_rx(i);
    unsigned seen = 0, sent = 0;
    int64_t last = -1;
    bool ordered = true;
    auto drain = [&] {
        while (uint16_t(seen) != r.used(0)) {
            uint32_t v = 0, id = 0;
            r.mem.load(NetRig::ring(0) + 0x4004 + 8 * (seen % 256), id);
            r.mem.load(NetRig::kBufs + 2048 * id + 12 + 14, v);
            ordered = ordered && v > last;
            last = v;
            r.give_rx(id);
            ++seen;
        }
    };
    while (!done) {
        drain();
        r.kick(0);
        r.send(make_frame(60, sent++));
        r.ack();
    }
    network.join();
    for (int i = 0; i < 20; ++i) { r.kick(0); drain(); }
    CHECK(ordered && seen > 100 && !r.broken() && !r.irq.bad());
    CHECK(r.wire.take().size() == sent);
}

void net_fuzz() {
    std::mt19937_64 rng(0xBADCAB1E);
    NetRig r;
    int broken = 0, sent = 0;
    auto addr = [&]() -> uint64_t {
        switch (rng() % 8) {
        case 0: return rng();
        case 1: return kRam - rng() % 2048;
        case 2: return NetRig::kRings + rng() % 0x10000;   // the rings themselves
        default: return NetRig::kBufs + rng() % 0x40000;
        }
    };
    for (int i = 0; i < 20000; ++i) {
        r.init(1u << (rng() % 9));
        for (int k = 0; k < 6; ++k) {
            const int q = int(rng() % 2);
            const unsigned head = unsigned(rng() % r.num), parts = 1 + unsigned(rng() % 4);
            for (unsigned c = 0, at = head; c < parts; ++c) {
                const unsigned next = rng() % 32 ? (at + 1) % r.num : unsigned(rng());
                unsigned flags = (c + 1 < parts ? NEXT : 0) | (q == 0 ? WRITE : 0);
                if (rng() % 32 == 0) flags = unsigned(rng());
                r.desc(q, at, addr(), rng() % 8 ? uint32_t(rng() % 2048) : uint32_t(rng()), flags, next);
                at = next % r.num;
            }
            r.push(q, rng() % 32 ? head : unsigned(rng()));
            if (rng() % 64 == 0) r.mem.store(NetRig::ring(q) + 0x2002, uint16_t(rng()));
            r.kick(rng() % 16 ? q : int(rng()));
            uint8_t f[1514] = {};
            r.dev->receive(f, rng() % 1600 > 1514 ? 0 : rng() % 1515);
        }
        broken += r.broken();
        for (auto& f : r.wire.take()) {
            ++sent;
            CHECK(f.size() >= 14 && f.size() <= 1514);
        }
        for (int k = 0; k < 4; ++k)
            r.bus.mmio_write(layout::kVirtioNetBase + (rng() % 0x48) * 4, 1u << (rng() % 4), rng() % 2 ? rng() % 16 : rng());
    }
    CHECK(broken > 1000 && sent > 1000 && !r.irq.bad());
    r.init();
    auto f = make_frame(60, 9);
    r.send(f);
    auto got = r.wire.take();
    CHECK(got.size() == 1 && got[0] == f);              // recovers after a reset
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const struct { const char* name; void (*fn)(); } tests[] = {
        {"serial_linux_detection", serial_linux_detection}, {"serial_registers", serial_registers},
        {"serial_output", serial_output}, {"serial_blocked_sink", serial_blocked_sink},
        {"serial_thre_interrupt", serial_thre_interrupt}, {"serial_receive", serial_receive},
        {"serial_priority_and_overrun", serial_priority_and_overrun},
        {"serial_loopback_and_out2", serial_loopback_and_out2}, {"serial_threads", serial_threads},
        {"serial_fuzz", serial_fuzz}, {"virtio_identity", virtio_identity},
        {"virtio_negotiation", virtio_negotiation}, {"virtio_round_trip", virtio_round_trip},
        {"virtio_framing", virtio_framing}, {"virtio_interrupts", virtio_interrupts},
        {"virtio_read_only", virtio_read_only}, {"virtio_open_errors", virtio_open_errors},
        {"virtio_bad_requests", virtio_bad_requests}, {"virtio_broken_rings", virtio_broken_rings},
        {"virtio_self_modifying", virtio_self_modifying}, {"virtio_fuzz", virtio_fuzz},
        {"net_identity", net_identity}, {"net_transmit", net_transmit}, {"net_receive", net_receive},
        {"net_threads", net_threads}, {"net_fuzz", net_fuzz},
    };
    for (auto& t : tests) {
        auto start = std::chrono::steady_clock::now();
        try {
            t.fn();
        } catch (const std::exception& e) {
            std::printf("exception: %s\n", e.what());
            CHECK(!"unexpected exception");
        }
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        std::printf("  %-28s %lld ms\n", t.name, static_cast<long long>(ms.count()));
    }
    return check_summary("test_io");
}
