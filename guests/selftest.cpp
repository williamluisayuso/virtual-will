// Checks the virtual machine from the inside. Prints "PASS name", "FAIL name" or
// "SKIP name (reason)" per check and exits with the number of failures.
#include "selftest.h"
#include "longmode.h"
#include <initializer_list>

static uint32_t g_ram, g_failures;
static bool g_halt_safe;    // the APIC timer is running, so HLT always wakes up
static volatile uint32_t g_pit_ticks, g_apic_ticks;

bool check(const char* name, bool ok) {
    put(ok ? "PASS " : "FAIL ");
    put(name);
    put("\n");
    if (!ok) ++g_failures;
    return ok;
}
void skip(const char* name, const char* why) {
    put("SKIP ");
    put(name);
    put(" (");
    put(why);
    put(")\n");
}

bool wait_for(bool (*done)(), uint32_t ms) {
    Deadline d(ms);
    for (;;) {
        // STI takes effect after the next instruction, so no wakeup is lost
        // between the test and HLT.
        asm volatile("cli");
        bool ok = done();
        if (!ok && g_halt_safe) asm volatile("sti; hlt");
        else asm volatile("sti; pause");
        if (ok) return true;
        if (d.expired()) return done();
    }
}

// ---- RAM ----
static bool test_ram() {
    constexpr unsigned kWords = 1024;
    const uint32_t bases[] = {0x200000, 0x500000, g_ram / 2, g_ram - 0x100000, g_ram - kWords * 4};
    auto value = [](uint32_t addr, uint32_t seed) { return (addr * 2654435761u) ^ seed; };
    // Fill every area before checking any, to catch addresses that alias.
    for (uint32_t seed : {0x5A5A5A5Au, 0xA5A5A5A5u}) {
        for (uint32_t b : bases)
            for (unsigned i = 0; i < kWords; ++i)
                reinterpret_cast<volatile uint32_t*>(b)[i] = value(b + i * 4, seed);
        for (uint32_t b : bases)
            for (unsigned i = 0; i < kWords; ++i)
                if (reinterpret_cast<volatile uint32_t*>(b)[i] != value(b + i * 4, seed)) return false;
    }
    return true;
}

// ---- CPUID ----
static bool test_cpuid() {
    uint32_t a = 0x40000000, b, c, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    // "Virt" "ualW" "ill\0"
    return b == 0x74726956 && c == 0x576C6175 && d == 0x006C6C69;
}

// ---- Timers ----
static bool test_pm_timer() {
    uint32_t first = pm_now();
    for (int i = 0; i < 100000; ++i)
        if (pm_now() != first) return true;
    return false;
}

static bool start_apic_timer() {
    constexpr uint32_t kLvt = kLapic + 0x320, kInitial = kLapic + 0x380, kCurrent = kLapic + 0x390;
    mmio_write(kLapic + 0x3E0, 0xB);        // divide by 1
    mmio_write(kLvt, 1u << 16);             // masked while measuring
    mmio_write(kInitial, 0xFFFFFFFF);
    for (Deadline d(10); !d.expired();) {}
    uint32_t per_10ms = 0xFFFFFFFF - mmio_read(kCurrent);
    mmio_write(kInitial, 0);
    if (per_10ms < 1000 || per_10ms == 0xFFFFFFFF) return false;
    set_handler(kVecApicTimer, [] { g_apic_ticks = g_apic_ticks + 1; });
    mmio_write(kLvt, (1u << 17) | kVecApicTimer);   // periodic
    mmio_write(kInitial, per_10ms);
    return wait_for([] { return g_apic_ticks >= 5; }, 2000);
}

static void test_pit() {
    set_handler(kVecPit, [] { g_pit_ticks = g_pit_ticks + 1; });
    ioapic_route(2, kVecPit);
    constexpr uint16_t kDivisor = 11932;    // 1193182 Hz / 11932 = 100 Hz
    outb(0x43, 0x34);                       // channel 0, both bytes, mode 2
    outb(0x40, kDivisor & 0xFF);
    outb(0x40, kDivisor >> 8);

    static uint32_t s_target;
    auto reached = [] { return g_pit_ticks >= s_target; };
    s_target = 1;
    if (!check("pit-interrupt", wait_for(reached, 1000))) return;
    // Start on a tick edge, then time 100 ticks (one second).
    uint32_t start = pm_now();
    s_target = g_pit_ticks + 100;
    bool arrived = wait_for(reached, 5000);
    uint32_t elapsed = pm_now() - start;
    if (g_halt_safe) check("pit-hlt", arrived);
    else skip("pit-hlt", "no APIC timer to guarantee a wakeup");
    // Generous, because the host schedules us: 0.8 to 1.25 seconds.
    if (!check("pit-rate", arrived && elapsed > kPmHz / 5 * 4 && elapsed < kPmHz / 4 * 5)) {
        put("  100 ticks took ");
        put_dec(elapsed / (kPmHz / 1000));
        put(" ms\n");
    }
    ioapic_mask(2);
}

// ---- RTC ----
static uint8_t cmos(uint8_t reg) {
    outb(0x70, reg);
    return inb(0x71);
}
struct RtcTime { uint8_t sec, min, hour, day, month, year; };
static bool rtc_read(RtcTime& t) {
    for (Deadline d(1500); cmos(0x0A) & 0x80;)      // update in progress
        if (d.expired()) return false;
    t = {cmos(0), cmos(2), cmos(4), cmos(7), cmos(8), cmos(9)};
    return true;
}
static bool test_rtc() {
    RtcTime t;
    if (!rtc_read(t)) return false;
    uint8_t b = cmos(0x0B);
    if (!(b & 2)) t.hour &= 0x7F;   // 12-hour clock: drop the PM flag
    if (!(b & 4)) {     // BCD
        for (uint8_t* p : {&t.sec, &t.min, &t.hour, &t.day, &t.month, &t.year}) {
            if ((*p & 15) > 9 || (*p >> 4) > 9) return false;
            *p = uint8_t((*p >> 4) * 10 + (*p & 15));
        }
    }
    bool hour_ok = (b & 2) ? t.hour < 24 : t.hour >= 1 && t.hour <= 12;
    return t.sec < 60 && t.min < 60 && hour_ok && t.day >= 1 && t.day <= 31 &&
           t.month >= 1 && t.month <= 12 && t.year < 100;
}
static bool test_rtc_advances() {
    static uint8_t s_first;
    RtcTime t;
    if (!rtc_read(t)) return false;
    s_first = t.sec;
    return wait_for([] { RtcTime n; return rtc_read(n) && n.sec != s_first; }, 2500);
}

// ---- ACPI ----
static uint32_t load32(uint32_t addr) { return *reinterpret_cast<volatile uint32_t*>(addr); }
static uint64_t load64(uint32_t addr) { return load32(addr) | uint64_t(load32(addr + 4)) << 32; }
static bool sums_to_zero(uint32_t addr, uint32_t len) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; ++i) sum = uint8_t(sum + *reinterpret_cast<volatile uint8_t*>(addr + i));
    return sum == 0;
}
static uint32_t find_rsdp() {
    for (uint32_t a = 0xE0000; a < 0x100000 - 36; a += 16)
        if (load32(a) == 0x20445352 && load32(a + 4) == 0x20525450)     // "RSD PTR "
            return a;
    return 0;
}
static constexpr uint32_t sig(const char (&s)[5]) {
    return uint32_t(s[0]) | uint32_t(s[1]) << 8 | uint32_t(s[2]) << 16 | uint32_t(s[3]) << 24;
}
// A table with this signature, inside RAM, with a sane length and checksum.
static bool table_ok(uint64_t addr, uint32_t signature) {
    if (addr < 0x400 || addr > g_ram - 36 || load32(uint32_t(addr)) != signature) return false;
    uint32_t len = load32(uint32_t(addr) + 4);
    return len >= 36 && len < 0x10000 && len <= g_ram - uint32_t(addr) && sums_to_zero(uint32_t(addr), len);
}
static bool test_acpi_tables(uint32_t rsdp) {
    uint64_t xsdt = load64(rsdp + 24);
    if (!table_ok(xsdt, sig("XSDT"))) return false;
    bool fadt_ok = false, madt_ok = false;
    uint32_t base = uint32_t(xsdt), len = load32(base + 4);
    for (uint32_t off = 36; off + 8 <= len; off += 8) {
        uint64_t t = load64(base + off);
        if (table_ok(t, sig("APIC"))) madt_ok = true;
        // The FADT must lead to a valid DSDT, or the OS cannot power off.
        if (table_ok(t, sig("FACP"))) {
            uint32_t fadt = uint32_t(t);
            uint64_t dsdt = load32(fadt + 4) >= 148 ? load64(fadt + 140) : 0;
            if (!dsdt) dsdt = load32(fadt + 40);
            fadt_ok = table_ok(dsdt, sig("DSDT"));
        }
    }
    return fadt_ok && madt_ok;
}

// ---- Long mode ----
alignas(4096) static uint64_t g_pml4[512], g_pdpt[512], g_pd[4][512];

static void test_long_mode() {
    uint32_t a = 0x80000001, b, c = 0, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    if (!(d & (1u << 29))) {
        check("long-mode", false);
        return;
    }
    // Identity-map 4 GiB with 2 MiB pages; the last GiB is devices, so uncached.
    g_pml4[0] = uint32_t(g_pdpt) | 3;
    for (uint32_t gib = 0; gib < 4; ++gib) {
        g_pdpt[gib] = uint32_t(g_pd[gib]) | 3;
        for (uint32_t i = 0; i < 512; ++i)
            g_pd[gib][i] = ((gib << 30) | (i << 21)) | 0x83 | (gib == 3 ? 0x18 : 0);
    }
    LongModeArgs args{};
    args.cr3 = uint32_t(g_pml4);
    args.a = 0x9E3779B97F4A7C15;
    args.b = 0xFEDCBA9876543210;
    mmio_write(kIoApic, 1);         // select the version register for the MMIO read
    args.mmio_addr = kIoApic + 0x10;
    uint32_t expected = mmio_read(kIoApic + 0x10);

    asm volatile("cli");
    long_mode_run(&args);
    asm volatile("sti");

    check("long-mode", (args.efer & 0x500) == 0x500 && args.mul_lo == 0x5534DE8EE5C7DB50 &&
                           args.mul_hi == 0x9D8375C53037F2FF && args.rolled_sum == 0x68A3EB3D5C4B3A28);
    check("long-mode-mmio", expected != ~0u && args.mmio_value == expected);
}

int guest_main(uint32_t ram_bytes) {
    g_ram = ram_bytes;
    put("Virtual Will self-test, RAM ");
    put_dec(g_ram >> 20);
    put(" MiB\n");

    if (g_ram >= (16u << 20)) check("ram", test_ram());
    else check("ram", false);       // EBX is wrong: the layout guarantees 16 MiB
    check("cpuid-signature", test_cpuid());
    check("pm-timer", test_pm_timer());

    interrupts_init();
    if (check("lapic-enable", lapic_enable())) {
        g_halt_safe = check("lapic-timer", start_apic_timer());
        test_pit();
    }
    check("rtc-fields", test_rtc());
    check("rtc-advances", test_rtc_advances());

    uint32_t rsdp = find_rsdp();
    bool v2 = rsdp && *reinterpret_cast<uint8_t*>(rsdp + 15) >= 2;
    if (check("acpi-rsdp", rsdp && sums_to_zero(rsdp, 20) && (!v2 || sums_to_zero(rsdp, 36))))
        check("acpi-tables", v2 && test_acpi_tables(rsdp));

    test_long_mode();
    test_virtio_blk();

    put("Failures: ");
    put_dec(g_failures);
    put("\n");
    return int(g_failures);
}
