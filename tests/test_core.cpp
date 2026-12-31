// Runs small hand-assembled guests on the real Windows Hypervisor Platform.
// Every guest runs under a watchdog, so a bug shows up as a failure, not a hang.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <initializer_list>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "vw/hypervisor.h"
#include "vw/layout.h"

using namespace vw;
using Kind = RunResult::Kind;
using namespace std::chrono_literals;

namespace {

constexpr uint64_t kRam = layout::kMinRam;
constexpr uint32_t kCode = 0x1000, kIdt = 0x2000, kIdtr = 0x2F00, kHandlers = 0x3000;
constexpr uint32_t kOut = 0x4000;       // guests store results here
constexpr uint32_t kStack = 0x8000;
constexpr uint32_t kDev = 0xD0000000;   // test MMIO device
constexpr uint16_t kPort = 0x500;       // test port device, 16 ports
constexpr uint16_t kReport = 0x80;      // guest progress counter
constexpr uint32_t kApic = 0xFEE00000;
constexpr int kTimeout = 9999;          // exit code used by the watchdog

// Kills the process if a step makes no progress even after a stop request.
class Watchdog {
public:
    Watchdog(const char* what, std::function<void()> on_timeout)
        : thread_([this, what, on_timeout = std::move(on_timeout)] {
              std::unique_lock lock(m_);
              if (cv_.wait_for(lock, 10s, [&] { return done_; })) return;
              std::printf("TIMEOUT: %s\n", what);
              if (on_timeout) on_timeout();
              if (cv_.wait_for(lock, 5s, [&] { return done_; })) return;
              std::printf("HANG: %s ignored the stop request\n", what);
              std::fflush(stdout);
              TerminateProcess(GetCurrentProcess(), 3);
          }) {}
    ~Watchdog() {
        { std::lock_guard lock(m_); done_ = true; }
        cv_.notify_all();
        thread_.join();
    }

private:
    std::mutex m_;
    std::condition_variable cv_;
    bool done_ = false;
    std::thread thread_;
};

struct Access {
    uint64_t addr;
    unsigned size;
    uint64_t value;
    bool operator==(const Access&) const = default;
};

struct TestPorts : PioDevice {
    std::vector<Access> writes, reads;
    uint32_t next = 0x44332211;
    uint32_t pio_read(uint16_t port, unsigned size) override {
        uint32_t v = next;
        next += 0x01010101;
        reads.push_back({port, size, v});
        return v;
    }
    void pio_write(uint16_t port, unsigned size, uint32_t v) override {
        writes.push_back({port, size, v});
    }
};

struct ReportPort : PioDevice {
    std::atomic<uint32_t> value{0};
    uint32_t pio_read(uint16_t, unsigned) override { return value; }
    void pio_write(uint16_t, unsigned, uint32_t v) override { value = v; }
    bool wait_for(uint32_t v) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (value != v && std::chrono::steady_clock::now() < deadline) SwitchToThread();
        return value == v;
    }
};

struct ExitPort : PioDevice {   // stops the VM from inside a device callback
    VmControl* ctl = nullptr;
    uint32_t writes = 0;
    uint32_t pio_read(uint16_t, unsigned) override { return 0; }
    void pio_write(uint16_t, unsigned, uint32_t v) override {
        ++writes;
        ctl->request_stop(static_cast<int>(v & 0xFF));
    }
};

struct TestMmio : MmioDevice {
    std::vector<uint8_t> bytes;
    std::vector<Access> writes, reads;
    TestMmio() : bytes(0x3000) {
        for (size_t i = 0; i < bytes.size(); ++i) bytes[i] = pattern(i);
    }
    static uint8_t pattern(uint64_t i) { return static_cast<uint8_t>(i * 7 + (i >> 8) + 3); }
    uint64_t mmio_read(uint64_t off, unsigned size) override {
        uint64_t v = 0;
        if (size <= 8 && off + size <= bytes.size()) std::memcpy(&v, &bytes[off], size);
        reads.push_back({off, size, v});
        return v;
    }
    void mmio_write(uint64_t off, unsigned size, uint64_t v) override {
        if (size <= 8 && off + size <= bytes.size()) std::memcpy(&bytes[off], &v, size);
        writes.push_back({off, size, v});
    }
};

uint64_t pattern(uint64_t off, unsigned size) {
    uint64_t v = 0;
    for (unsigned i = 0; i < size; ++i) v |= uint64_t(TestMmio::pattern(off + i)) << (8 * i);
    return v;
}

// Tiny assembler for the instructions used often; the rest is raw bytes.
struct Code {
    std::vector<uint8_t> b;
    Code& op(std::initializer_list<int> bytes) {
        for (int x : bytes) b.push_back(static_cast<uint8_t>(x));
        return *this;
    }
    Code& d16(uint16_t v) { return op({v & 0xFF, v >> 8}); }
    Code& d32(uint32_t v) { return d16(static_cast<uint16_t>(v)).d16(static_cast<uint16_t>(v >> 16)); }
    Code& d64(uint64_t v) { return d32(static_cast<uint32_t>(v)).d32(static_cast<uint32_t>(v >> 32)); }
    Code& eax(uint32_t v) { return op({0xB8}).d32(v); }   // mov r32, imm32
    Code& ecx(uint32_t v) { return op({0xB9}).d32(v); }
    Code& edx(uint32_t v) { return op({0xBA}).d32(v); }
    Code& ebx(uint32_t v) { return op({0xBB}).d32(v); }
    Code& esi(uint32_t v) { return op({0xBE}).d32(v); }
    Code& edi(uint32_t v) { return op({0xBF}).d32(v); }
    Code& load(uint32_t a) { return op({0xA1}).d32(a); }    // mov eax, [a]
    Code& store(uint32_t a) { return op({0xA3}).d32(a); }   // mov [a], eax
    Code& put32(uint32_t a, uint32_t v) { return op({0xC7, 0x05}).d32(a).d32(v); }
    Code& report() { return op({0xE7, kReport}); }          // out 0x80, eax
    Code& hang() { return op({0xF4, 0xEB, 0xFD}); }         // hlt; jmp back
    Code& exit(uint8_t code) {                              // mov al, code; out 0xF4, al
        return op({0xB0, code, 0xE6, layout::kDebugExit}).hang();
    }
};

struct Vm {
    GuestMemory mem;
    Bus bus;
    TestPorts ports;
    ReportPort report;
    ExitPort exit_port;
    TestMmio mmio;
    std::unique_ptr<Hypervisor> hv;

    explicit Vm(const Code& code, unsigned cpus = 1) : mem(kRam) {
        bus.add_pio(kPort, 16, &ports);
        bus.add_pio(kReport, 4, &report);
        bus.add_pio(layout::kDebugExit, 1, &exit_port);
        bus.add_mmio(kDev, mmio.bytes.size(), &mmio);
        hv = Hypervisor::create(mem, bus, cpus);
        exit_port.ctl = hv.get();
        const uint64_t gdt[] = {0, 0, 0x00CF9B000000FFFF, 0x00CF93000000FFFF, 0x00AF9B000000FFFF};
        mem.store(layout::kGdt, gdt);
        mem.write(kCode, code.b.data(), code.b.size());
        CpuEntry e;
        e.eip = kCode;
        e.esp = kStack;
        e.ebx = 0x12345678;
        e.esi = 0x9ABCDEF0;
        e.gdt_base = layout::kGdt;
        e.gdt_limit = sizeof gdt - 1;
        hv->set_entry(e);
    }
    void handler(unsigned vector, const Code& c) {
        const uint32_t at = kHandlers + vector * 0x10;
        handler_at(vector, at, c);
    }
    void handler_at(unsigned vector, uint32_t at, const Code& c) {
        mem.write(at, c.b.data(), c.b.size());
        mem.store(kIdt + vector * 8, uint64_t(at & 0xFFFF) | 0x00100000ull | 0x8E00ull << 32 |
                                         uint64_t(at >> 16) << 48);
        mem.store(kIdtr, uint16_t(0x7FF));
        mem.store(kIdtr + 2, kIdt);
    }
    RunResult run(const char* what) {
        Watchdog dog(what, [this] { hv->request_stop(kTimeout); });
        return hv->run();
    }
    uint32_t out(unsigned i) {
        uint32_t v = 0;
        mem.load(kOut + i * 4, v);
        return v;
    }
};

bool exited(const RunResult& r, int code) {
    if (r.kind == Kind::Stopped && r.exit_code == code) return true;
    std::printf("  got kind %d, exit %d: %s\n", int(r.kind), r.exit_code, r.detail.c_str());
    return false;
}
bool contains(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

// Loads the IDT and turns the local APIC on.
Code with_interrupts() {
    Code c;
    c.op({0x0F, 0x01, 0x1D}).d32(kIdtr);     // lidt [kIdtr]
    c.put32(kApic + 0xF0, 0x1FF);            // SVR: enable, spurious vector 0xFF
    return c;
}
// Handler: count in [kOut], optional EOI, tell the host, return.
Code counting_handler(bool eoi = true) {
    Code c;
    c.op({0x50}).op({0xFF, 0x05}).d32(kOut); // push eax; inc dword [kOut]
    if (eoi) c.put32(kApic + 0xB0, 0);
    return c.load(kOut).report().op({0x58, 0xCF});   // pop eax; iretd
}

// ---------------------------------------------------------------- tests

void test_entry_state() {
    Code c;
    c.op({0x89, 0x1D}).d32(kOut);            // mov [out0], ebx
    c.op({0x89, 0x35}).d32(kOut + 4);        // mov [out1], esi
    c.op({0x89, 0x25}).d32(kOut + 8);        // mov [out2], esp
    c.op({0x0F, 0x20, 0xC0}).store(kOut + 12);   // mov eax, cr0
    c.op({0x9C, 0x58}).store(kOut + 16);     // pushfd; pop eax
    c.op({0x8C, 0xC8}).store(kOut + 20);     // mov eax, cs
    c.op({0x8C, 0xD8}).store(kOut + 24);     // mov eax, ds
    c.op({0x8E, 0xC0, 0x8E, 0xE8});          // mov es, ax; mov gs, ax (reads the GDT)
    c.op({0xEA}).d32(kCode + uint32_t(c.b.size()) + 6).d16(0x10);   // far jump to next
    c.exit(1);
    Vm vm(c);
    CHECK(exited(vm.run("entry state"), 1));
    CHECK(vm.out(0) == 0x12345678);
    CHECK(vm.out(1) == 0x9ABCDEF0);
    CHECK(vm.out(2) == kStack);
    CHECK((vm.out(3) & 0x80000001) == 1);    // protected mode, paging off
    CHECK((vm.out(4) & 0x202) == 2);         // interrupts off
    CHECK((vm.out(5) & 0xFFFF) == 0x10);
    CHECK((vm.out(6) & 0xFFFF) == 0x18);
}

void test_port_io() {
    Code c;
    c.edx(kPort).eax(0xAABBCCDD);
    c.op({0xEE, 0x66, 0xEF, 0xEF});          // out dx, al / ax / eax
    c.op({0xEC}).store(kOut);                // in al, dx
    c.eax(0xAABBCCDD).op({0x66, 0xED}).store(kOut + 4);   // in ax, dx
    c.eax(0xAABBCCDD).op({0xED}).store(kOut + 8);         // in eax, dx
    c.edx(0x9000).op({0xED}).store(kOut + 12);            // unclaimed port
    c.op({0xEF});
    c.exit(42);
    Vm vm(c);
    CHECK(exited(vm.run("port I/O"), 42));
    CHECK((vm.ports.writes == std::vector<Access>{
               {kPort, 1, 0xDD}, {kPort, 2, 0xCCDD}, {kPort, 4, 0xAABBCCDD}}));
    CHECK(vm.ports.reads.size() == 3);
    CHECK(vm.out(0) == 0xAABBCC11);          // upper bytes of EAX preserved
    CHECK(vm.out(1) == (0xAABB0000 | ((0x44332211 + 0x01010101) & 0xFFFF)));
    CHECK(vm.out(2) == 0x44332211 + 2 * 0x01010101);
    CHECK(vm.out(3) == 0xFFFFFFFF);
    CHECK(vm.exit_port.writes == 1);
}

void test_string_io() {
    constexpr uint32_t src = 0x5FFD;         // crosses a page boundary
    Code c;
    c.op({0xFC});                            // cld
    c.edx(kPort).esi(src).ecx(6).op({0xF3, 0x6E});               // rep outsb
    c.op({0x89, 0x35}).d32(kOut).op({0x89, 0x0D}).d32(kOut + 4); // save esi, ecx
    c.esi(src).ecx(2).op({0xF3, 0x66, 0x6F});                    // rep outsw
    c.edi(0x6FFE).ecx(3).op({0xF3, 0x6D});                       // rep insd, crosses a page
    c.op({0x89, 0x3D}).d32(kOut + 8);                            // save edi
    c.edi(kDev + 0x20).op({0x6D});                               // insd into device memory
    c.exit(2);
    Vm vm(c);
    vm.mem.write(src, "Hello!", 6);
    CHECK(exited(vm.run("string I/O"), 2));
    CHECK((vm.ports.writes == std::vector<Access>{
               {kPort, 1, 'H'}, {kPort, 1, 'e'}, {kPort, 1, 'l'}, {kPort, 1, 'l'},
               {kPort, 1, 'o'}, {kPort, 1, '!'}, {kPort, 2, 'H' | 'e' << 8},
               {kPort, 2, 'l' | 'l' << 8}}));
    CHECK(vm.out(0) == src + 6);
    CHECK(vm.out(1) == 0);
    CHECK(vm.out(2) == 0x6FFE + 12);
    for (uint32_t i = 0; i < 3; ++i) {
        uint32_t v = 0;
        vm.mem.load(0x6FFE + 4 * i, v);
        CHECK(v == 0x44332211 + i * 0x01010101);
    }
    CHECK((vm.mmio.writes == std::vector<Access>{{0x20, 4, 0x44332211 + 3 * 0x01010101}}));
}

void test_mmio() {
    Code c;
    c.ebx(kDev);
    c.op({0x31, 0xC0, 0x8A, 0x43, 0x01}).store(kOut);            // xor eax,eax; mov al,[ebx+1]
    c.op({0x66, 0x8B, 0x43, 0x02}).store(kOut + 4);              // mov ax,[ebx+2]
    c.op({0x8B, 0x43, 0x04}).store(kOut + 8);                    // mov eax,[ebx+4]
    c.op({0x0F, 0xB6, 0x43, 0x09}).store(kOut + 12);             // movzx eax, byte [ebx+9]
    c.eax(0x11223344);
    c.op({0x88, 0x43, 0x10, 0x66, 0x89, 0x43, 0x12, 0x89, 0x43, 0x14});  // 1, 2, 4 byte writes
    c.op({0xC7, 0x43, 0x18}).d32(0xCAFEF00D);                    // mov dword [ebx+0x18], imm
    c.op({0x81, 0x4B, 0x18}).d32(0x00000FF0);                    // or dword [ebx+0x18], imm
    c.load(0xE0000000).store(kOut + 16);                         // unclaimed address
    c.store(0xE0000000);
    c.op({0xFC}).esi(kDev + 0x100).edi(kOut + 0x100).ecx(4).op({0xF3, 0xA5});  // rep movsd in
    c.esi(kOut + 0x100).edi(kDev + 0x200).ecx(4).op({0xF3, 0xA5});             // rep movsd out
    c.exit(3);
    Vm vm(c);
    CHECK(exited(vm.run("MMIO"), 3));
    CHECK(vm.out(0) == pattern(1, 1));
    CHECK((vm.out(1) & 0xFFFF) == pattern(2, 2));
    CHECK(vm.out(2) == pattern(4, 4));
    CHECK(vm.out(3) == pattern(9, 1));
    CHECK(vm.out(4) == 0xFFFFFFFF);
    auto& w = vm.mmio.writes;
    CHECK(w.size() == 9);
    if (w.size() == 9) {
        CHECK((w[0] == Access{0x10, 1, 0x44}));
        CHECK((w[1] == Access{0x12, 2, 0x3344}));
        CHECK((w[2] == Access{0x14, 4, 0x11223344}));
        CHECK((w[3] == Access{0x18, 4, 0xCAFEF00D}));
        CHECK((w[4] == Access{0x18, 4, 0xCAFEFFFD}));
    }
    for (uint32_t i = 0; i < 4; ++i) {
        CHECK(vm.out(0x40 + i) == pattern(0x100 + 4 * i, 4));
        CHECK(pattern(0x100 + 4 * i, 4) == *reinterpret_cast<uint32_t*>(&vm.mmio.bytes[0x200 + 4 * i]));
    }
}

void test_mmio_boundaries() {
    TestMmio edge;                           // a device directly above RAM
    Code c;
    c.load(uint32_t(kRam) - 2).store(kOut);  // two bytes of RAM, two of device
    c.eax(0xA1B2C3D4).store(uint32_t(kRam) - 1);
    c.load(kDev + 0xFFD).store(kOut + 4);    // crosses two device pages
    c.load(kDev + 0x3001 - 4).store(kOut + 8);   // runs off the end of the device
    c.load(0xFFFFFFFC).store(kOut + 12);     // top of the 32-bit address space
    c.exit(4);
    Vm vm(c);
    vm.bus.add_mmio(kRam, edge.bytes.size(), &edge);
    vm.mem.store(kRam - 2, uint16_t(0xBEEF));
    CHECK(exited(vm.run("MMIO boundaries"), 4));
    CHECK(vm.out(0) == (0xBEEF | pattern(0, 2) << 16));
    uint8_t last = 0;
    vm.mem.load(kRam - 1, last);
    CHECK(last == 0xD4);
    CHECK(edge.bytes[0] == 0xC3 && edge.bytes[1] == 0xB2 && edge.bytes[2] == 0xA1);
    CHECK(edge.bytes[3] == TestMmio::pattern(3));
    CHECK(vm.out(1) == pattern(0xFFD, 4));
    CHECK(vm.out(3) == 0xFFFFFFFF);
}

// 64-bit guest with paging: 8-byte MMIO, and accesses across virtual pages
// whose physical pages are not adjacent.
void test_long_mode() {
    constexpr uint32_t va = 0x40000000;
    Code c;
    c.eax(0x10000).op({0x0F, 0x22, 0xD8});            // cr3
    c.eax(0x20).op({0x0F, 0x22, 0xE0});               // cr4 = PAE
    c.ecx(0xC0000080).op({0x0F, 0x32, 0x0D}).d32(0x100).op({0x0F, 0x30});   // EFER.LME
    c.eax(0x80000011).op({0x0F, 0x22, 0xC0});         // cr0 = PG|ET|PE
    c.op({0xEA}).d32(kCode + uint32_t(c.b.size()) + 6).d16(0x20);           // to 64-bit code
    auto save = [&](uint32_t a) { c.op({0x48, 0x89, 0x04, 0x25}).d32(a); }; // mov [a], rax
    c.ebx(va);
    c.op({0x48, 0x8B, 0x43, 0x08}); save(kOut);                       // mov rax, [rbx+8]
    c.op({0x48, 0xB8}).d64(0x1122334455667788).op({0x48, 0x89, 0x43, 0x10});  // mov [rbx+16], rax
    c.op({0x48, 0x83, 0xC8, 0xFF}).edx(kPort).op({0xED}); save(kOut + 8);     // rax=-1; in eax, dx
    c.op({0x48, 0x83, 0xC8, 0xFF}).op({0x8B, 0x83}).d32(0xFFE); save(kOut + 16);  // mov eax, [rbx+0xFFE]
    c.op({0x48, 0x8B, 0x83}).d32(0x2FFC); save(kOut + 24);            // mov rax, [rbx+0x2FFC]
    c.exit(5);
    Vm vm(c);
    vm.mem.store(0x10000, uint64_t(0x11003));         // PML4 -> PDPT
    vm.mem.store(0x11000, uint64_t(0x12003));         // first GiB -> PD
    vm.mem.store(0x11008, uint64_t(0x13003));         // second GiB -> PD
    for (uint64_t i = 0; i < 8; ++i) vm.mem.store(0x12000 + i * 8, i << 21 | 0x83);
    vm.mem.store(0x13000, uint64_t(0x14003));
    const uint64_t pt[] = {kDev + 0x1003ull, kDev + 0x0003ull, 0x5003, kDev + 0x2003ull};
    vm.mem.store(0x14000, pt);
    vm.mem.store(0x5FFC, 0xDDCCBBAAu);
    CHECK(exited(vm.run("long mode"), 5));
    auto out64 = [&](unsigned i) { return vm.out(i * 2) | uint64_t(vm.out(i * 2 + 1)) << 32; };
    CHECK(out64(0) == pattern(0x1008, 8));
    CHECK((vm.mmio.writes == std::vector<Access>{{0x1010, 8, 0x1122334455667788}}));
    CHECK(out64(1) == 0x44332211);                    // upper half of RAX cleared
    CHECK(out64(2) == (pattern(0x1FFE, 2) | pattern(0, 2) << 16));
    CHECK(out64(3) == (0xDDCCBBAAull | pattern(0x2000, 4) << 32));
}

void test_cpuid() {
    Code c;
    uint32_t at = kOut;
    for (uint32_t leaf : {0x40000000u, 0x40000001u, 0x40000003u, 1u, 0x80000001u, 0u}) {
        c.eax(leaf).ecx(0).op({0x0F, 0xA2}).store(at);
        c.op({0x89, 0x1D}).d32(at + 4).op({0x89, 0x0D}).d32(at + 8).op({0x89, 0x15}).d32(at + 12);
        at += 16;
    }
    // Leaf 1 must track CR4.OSXSAVE: mov eax, cr4; or eax, 1 << 18; mov cr4, eax
    c.op({0x0F, 0x20, 0xE0, 0x0D}).d32(1u << 18).op({0x0F, 0x22, 0xE0});
    c.eax(1).op({0x0F, 0xA2, 0x89, 0x0D}).d32(at);
    c.exit(6);
    Vm vm(c);
    CHECK(exited(vm.run("CPUID"), 6));
    char name[13] = {};
    vm.mem.read(kOut + 4, name, 12);
    CHECK(std::string(name) == "VirtualWill");
    CHECK(vm.out(0) == 0x40000000);
    for (unsigned i = 4; i < 12; ++i) CHECK(vm.out(i) == 0);
    const uint32_t ecx1 = vm.out(14), edx1 = vm.out(15), ecx8 = vm.out(18);
    CHECK(ecx1 >> 31 == 1);                           // hypervisor present
    CHECK((ecx1 & (1u << 3 | 1u << 5 | 1u << 21)) == 0);
    CHECK((edx1 & (1u << 9)) != 0);                   // local APIC
    CHECK((ecx8 & (1u << 2 | 1u << 29)) == 0);
    CHECK((ecx1 & (1u << 26)) != 0);                  // XSAVE
    CHECK((ecx1 & (1u << 27)) == 0 && (vm.out(24) & (1u << 27)) != 0);   // OSXSAVE
    CHECK(vm.out(20) >= 1);                           // leaf 0 passes through
}

void test_msr() {
    Code c = with_interrupts();
    c.eax(1).edx(1).ecx(0x34).op({0x0F, 0x32}).store(kOut + 4);      // benign: zero
    c.op({0x89, 0x15}).d32(kOut + 8);
    c.eax(5).op({0x0F, 0x30});                                       // benign write
    c.ecx(0x12345).op({0x0F, 0x32});                                 // unknown read: #GP
    c.ecx(0x12345).op({0x0F, 0x30});                                 // unknown write: #GP
    c.ecx(0x40000000).op({0x0F, 0x32});                              // Hyper-V MSR: #GP
    c.exit(7);
    Vm vm(c);
    Code gp;   // inc [kOut]; pop [kOut+12] (error code); add dword [esp], 2; iretd
    gp.op({0xFF, 0x05}).d32(kOut).op({0x8F, 0x05}).d32(kOut + 12);
    gp.op({0x83, 0x04, 0x24, 0x02, 0xCF});
    vm.handler_at(13, 0x7000, gp);
    vm.mem.store(kOut + 12, 0xFFFFFFFFu);
    CHECK(exited(vm.run("MSR"), 7));
    CHECK(vm.out(0) == 3);
    CHECK(vm.out(1) == 0 && vm.out(2) == 0);
    CHECK(vm.out(3) == 0);
}

void test_stop_external(const char* what, std::initializer_list<int> loop) {
    Code c;
    c.eax(1).report().op(loop);
    Vm vm(c);
    std::thread stopper([&] {
        vm.report.wait_for(1);
        std::this_thread::sleep_for(20ms);   // let it settle into the loop
        vm.hv->request_stop(77);
    });
    CHECK(exited(vm.run(what), 77));
    stopper.join();
}

void test_stop_before_run() {
    {   // Windows allows only one VM with memory per process, so one at a time.
        Vm vm(Code{}.exit(1));
        vm.hv->request_reset();
        vm.hv->request_stop(6);
        CHECK(vm.run("reset before run").kind == Kind::Reset);
        CHECK(vm.exit_port.writes == 0);
    }
    Vm vm(Code{}.exit(1));
    vm.hv->request_stop(-5);
    vm.hv->request_stop(6);
    CHECK(exited(vm.run("stop before run"), -5));    // the first call wins
    CHECK(vm.exit_port.writes == 0);                 // the guest never ran
    CHECK(exited(vm.run("run after stop"), -5));
}

void test_reset_from_thread() {
    Code c;
    c.op({0xEB, 0xFE});
    Vm vm(c);
    std::thread t([&] { std::this_thread::sleep_for(20ms); vm.hv->request_reset(); });
    CHECK(vm.run("reset from a thread").kind == Kind::Reset);
    t.join();
}

// Stops at many different moments around entry to the guest. A lost wake-up
// would leave run() blocked and trip the watchdog.
void test_stop_race() {
    int good = 0;
    constexpr int kRounds = 150;
    for (int i = 0; i < kRounds; ++i) {
        Code c;
        if (i & 1) c.hang(); else c.op({0xEB, 0xFE});
        Vm vm(c);
        std::atomic<bool> go{false};
        std::vector<std::thread> threads;
        for (int t = 0; t < 3; ++t)
            threads.emplace_back([&, t] {
                while (!go) YieldProcessor();
                for (int n = 0; n < i * 60 + t * 7; ++n) YieldProcessor();
                vm.hv->request_stop(100 + t);
            });
        go = true;
        const RunResult r = vm.run("stop race");
        for (auto& t : threads) t.join();
        const RunResult again = vm.run("stop race, second run");
        good += r.kind == Kind::Stopped && r.exit_code >= 100 && r.exit_code < 103 &&
                again.exit_code == r.exit_code;
    }
    CHECK(good == kRounds);
}

// REP with a huge count spends its time in the emulator, not in the guest.
void test_stop_during_rep() {
    for (int kind = 0; kind < 2; ++kind) {
        Code c;
        c.eax(1).report().op({0xFC}).ecx(0xFFFFFFFF).edx(0x9000);
        if (kind == 0) c.esi(0x5000).op({0xF3, 0x6E});                 // rep outsb
        else c.edi(0xE0000000).op({0xF3, 0xAA});                       // rep stosb to nowhere
        c.exit(1);
        Vm vm(c);
        std::thread stopper([&] {
            vm.report.wait_for(1);
            std::this_thread::sleep_for(20ms);
            vm.hv->request_stop(8);
        });
        CHECK(exited(vm.run("stop during REP"), 8));
        stopper.join();
    }
}

void test_fatal_exits() {
    {
        Vm vm(Code{}.op({0x0F, 0x0B}));              // ud2 with no IDT
        const RunResult r = vm.run("triple fault");
        CHECK(r.kind == Kind::TripleFault);
        CHECK(r.exit_code != 0);
        CHECK(contains(r.detail, "RIP="));
    }
    {
        Vm vm(Code{}.eax(0xE0000000).op({0xFF, 0xE0}));   // jmp to an unmapped address
        const RunResult r = vm.run("jump outside RAM");
        CHECK(r.kind == Kind::Error);
        CHECK(contains(r.detail, "0xE0000000") && contains(r.detail, "RIP="));
    }
    {
        Vm vm(Code{}.op({0x0F, 0xAE, 0x05}).d32(0xE0000000));   // fxsave to MMIO
        const RunResult r = vm.run("instruction the emulator lacks");
        CHECK(r.kind == Kind::Error);
        CHECK(contains(r.detail, "emulated") && contains(r.detail, "0F AE 05"));
    }
}

// One interrupt at a time, each waking the guest from HLT (or a spin).
void test_interrupts(const char* what, bool halt, ApicMessage msg, bool logical_setup = false) {
    constexpr uint32_t kRounds = 200;
    Code c = with_interrupts();
    if (logical_setup) c.put32(kApic + 0xE0, 0xFFFFFFFF).put32(kApic + 0xD0, 0x01000000);
    c.op({0x31, 0xC0}).store(kApic + 0x80);          // TPR = 0
    c.eax(0x1000).report();                          // ready
    // loop: cli; cmp dword [kOut], kRounds; jae done; sti; hlt|nop; jmp loop
    c.op({0xFA, 0x81, 0x3D}).d32(kOut).d32(kRounds);
    c.op({0x73, 0x04, 0xFB, halt ? 0xF4 : 0x90, 0xEB, 0xEF});
    c.exit(9);
    Vm vm(c);
    vm.handler(msg.vector, counting_handler());
    std::thread sender([&] {
        if (!vm.report.wait_for(0x1000)) return;
        for (uint32_t i = 1; i <= kRounds; ++i) {
            vm.hv->send(msg);
            if (!vm.report.wait_for(i)) return;
        }
    });
    CHECK(exited(vm.run(what), 9));
    sender.join();
    CHECK(vm.out(0) == kRounds);
}

void test_nmi_and_bad_messages() {
    Code c = with_interrupts();
    c.eax(0x1000).report().op({0xFB}).hang();
    Vm vm(c);
    vm.handler(2, counting_handler(false));
    vm.handler_at(0x40, 0x7000, Code{}.exit(66));
    std::thread sender([&] {
        vm.report.wait_for(0x1000);
        vm.hv->send({.vector = 5});                              // illegal vector
        vm.hv->send({.vector = 0x40, .delivery_mode = 5});       // INIT: ignored
        vm.hv->send({.vector = 0x40, .delivery_mode = 7});       // ExtINT: ignored
        vm.hv->send({.vector = 0x40, .destination = 9});         // no such APIC
        std::this_thread::sleep_for(20ms);
        vm.hv->send({.delivery_mode = 4});                       // NMI
        CHECK(vm.report.wait_for(1));
        vm.hv->request_stop(10);
    });
    CHECK(exited(vm.run("NMI"), 10));
    sender.join();
    CHECK(vm.out(0) == 1);
}

struct EoiLog : EoiListener {
    std::atomic<int> count{0};
    std::atomic<int> vector{-1};
    void on_eoi(uint8_t v) override { vector = v; ++count; }
};

void test_eoi() {
    Code c = with_interrupts();
    c.eax(0x1000).report().op({0xFB}).hang();
    Vm vm(c);
    EoiLog log;
    vm.hv->set_eoi_listener(&log);
    vm.handler(0x51, counting_handler());
    vm.handler_at(0x62, 0x7000, counting_handler());
    std::thread sender([&] {
        CHECK(vm.report.wait_for(0x1000));
        vm.hv->send({.vector = 0x62});                           // edge: no callback
        CHECK(vm.report.wait_for(1));
        CHECK(log.count == 0);
        for (uint32_t i = 2; i < 12; ++i) {
            vm.hv->send({.vector = 0x51, .level = true});
            CHECK(vm.report.wait_for(i));                        // EOI precedes the report
            CHECK(log.count == int(i) - 1 && log.vector == 0x51);
        }
        vm.hv->request_stop(11);
    });
    CHECK(exited(vm.run("EOI"), 11));
    sender.join();
    CHECK(log.count == 10);
}

// send() from a device callback, on the vCPU thread itself.
void test_send_from_callback() {
    struct Dev : PioDevice {
        ApicSink* sink = nullptr;
        uint32_t pio_read(uint16_t, unsigned) override { return 0; }
        void pio_write(uint16_t, unsigned, uint32_t) override { sink->send({.vector = 0x55}); }
    } dev;
    Code c = with_interrupts();
    c.edx(0x700).op({0xEE, 0xFB});                   // out dx, al; sti
    c.op({0xF4, 0x83, 0x3D}).d32(kOut).op({0x01, 0x72, 0xF6});   // hlt; cmp [kOut],1; jb hlt
    c.exit(12);
    Vm vm(c);
    dev.sink = vm.hv.get();
    vm.bus.add_pio(0x700, 1, &dev);
    vm.handler(0x55, counting_handler());
    CHECK(exited(vm.run("send from callback"), 12));
    CHECK(vm.out(0) == 1);
}

// Windows' own APIC timer must wake a halted guest without help from us.
void test_apic_timer() {
    Code c = with_interrupts();
    c.put32(kApic + 0x3E0, 0xB).put32(kApic + 0x320, 0x20060);   // divide by 1; periodic, vector 0x60
    c.put32(kApic + 0x380, 1000000).op({0xFB});                  // initial count; sti
    c.op({0xF4, 0x83, 0x3D}).d32(kOut).op({0x05, 0x72, 0xF6});   // hlt; cmp [kOut],5; jb hlt
    c.exit(13);
    Vm vm(c);
    vm.handler(0x60, counting_handler());
    CHECK(exited(vm.run("APIC timer"), 13));
    CHECK(vm.out(0) >= 5);
}

// The first CPU starts the others, waits until each has counted itself in [kOut],
// reports 1 and goes on with `first`. The others go on with `others` (16-bit code).
constexpr uint32_t kOthers = 0x5000;
struct Smp : Vm {
    Smp(unsigned cpus, const Code& first, const Code& others) : Vm(start(cpus, first), cpus) {
        Code c;
        c.op({0x31, 0xC0, 0x8E, 0xD8});                    // xor ax, ax; mov ds, ax
        c.op({0xF0, 0xFF, 0x06}).d16(kOut);                // lock inc word [kOut]
        c.b.insert(c.b.end(), others.b.begin(), others.b.end());
        mem.write(kOthers, c.b.data(), c.b.size());
    }
    static Code start(unsigned cpus, const Code& first) {
        Code c = with_interrupts();
        c.put32(kApic + 0x300, 0xC4500).put32(kApic + 0x300, 0xC4600 | kOthers >> 12);   // INIT, SIPI
        c.op({0x83, 0x3D}).d32(kOut).op({int(cpus - 1), 0x72, 0xF7});   // cmp [kOut], n; jb back
        c.eax(1).report();
        c.b.insert(c.b.end(), first.b.begin(), first.b.end());
        return c;
    }
};

void test_several_cpus() {
    const Code spin = Code().op({0xEB, 0xFE}), halt = Code().op({0xF4, 0xEB, 0xFD});
    const Code leave = Code().op({0xB0, 9, 0xE6, layout::kDebugExit, 0xF4, 0xEB, 0xFD});
    const Code crash = Code().op({0x0F, 0x01, 0x1E}).d16(0x4100).op({0xCC});   // empty IDT; int3
    for (unsigned n : {2u, 4u, 8u}) {
        for (const Code& others : {spin, halt}) {
            {
                Smp vm(n, Code().exit(7), others);
                CHECK(exited(vm.run("first CPU stops the rest"), 7));
                CHECK(vm.out(0) == n - 1);
            }
            for (const Code& first : {spin, halt}) {
                Smp vm(n, first, others);
                std::thread t([&] {
                    CHECK(vm.report.wait_for(1));
                    vm.hv->request_stop(5);
                });
                CHECK(exited(vm.run("stop several CPUs"), 5));
                t.join();
            }
        }
        {
            Smp vm(n, halt, leave);     // all others at once; the first one wins
            CHECK(exited(vm.run("another CPU stops the VM"), 9));
        }
        {
            Smp vm(n, spin, crash);
            const RunResult r = vm.run("another CPU crashes");
            CHECK(r.kind == Kind::TripleFault && contains(r.detail, "(CPU ") && !contains(r.detail, "(CPU 0)"));
        }
        {
            Vm vm(Code().exit(3), n);   // the others are never started
            CHECK(exited(vm.run("unused CPUs"), 3));
        }
    }
    for (int i = 0; i < 200; ++i) {     // a stop at any moment of the start
        Smp vm(4, spin, spin);
        std::thread t([&] {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(i * 10);
            while (std::chrono::steady_clock::now() < until) {}
            vm.hv->request_stop(5);
        });
        CHECK(exited(vm.run("stop while starting"), 5));
        t.join();
    }
    GuestMemory mem(kRam);
    Bus bus;
    for (unsigned n : {0u, 9u}) {
        bool refused = false;
        try { Hypervisor::create(mem, bus, n); } catch (const std::runtime_error&) { refused = true; }
        CHECK(refused);
    }
}

void test_create_destroy() {
    for (int i = 0; i < 20; ++i) {
        GuestMemory mem(kRam);
        Bus bus;
        auto hv = Hypervisor::create(mem, bus);
        hv->send({.vector = 0x40});                  // harmless before run()
    }
    CHECK(true);
}

}  // namespace

int main() try {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    test_entry_state();
    test_port_io();
    test_string_io();
    test_mmio();
    test_mmio_boundaries();
    test_long_mode();
    test_cpuid();
    test_msr();
    test_stop_external("stop while spinning", {0xEB, 0xFE});
    test_stop_external("stop while halted", {0xFB, 0xF4, 0xEB, 0xFD});
    test_stop_external("stop while halted, interrupts off", {0xF4, 0xEB, 0xFD});
    test_stop_before_run();
    test_reset_from_thread();
    test_stop_race();
    test_stop_during_rep();
    test_fatal_exits();
    test_interrupts("interrupt, halted", true, {.vector = 0x40});
    test_interrupts("interrupt, spinning", false, {.vector = 0x40});
    test_interrupts("interrupt, lowest priority", true, {.vector = 0x41, .delivery_mode = 1});
    test_interrupts("interrupt, logical", true,
                    {.vector = 0x42, .logical_dest = true, .destination = 1}, true);
    test_interrupts("interrupt, broadcast", true, {.vector = 0x43, .destination = 0xFF});
    test_nmi_and_bad_messages();
    test_eoi();
    test_send_from_callback();
    test_apic_timer();
    test_several_cpus();
    test_create_destroy();
    return check_summary("core");
} catch (const std::exception& e) {
    std::printf("core: aborted: %s\n", e.what());
    return 1;
}
