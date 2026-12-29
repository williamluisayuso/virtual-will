#include "interrupts.h"

extern const uint8_t isr_stubs[] asm("isr_stubs");
extern const uint8_t isr_spurious[] asm("isr_spurious");

struct IsrFrame {   // matches isr.S
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
    uint32_t vector, error, eip, cs, eflags;
};
void isr_dispatch(const IsrFrame* f) asm("isr_dispatch");

static void (*g_handlers[kVectors])();

struct [[gnu::packed]] TablePtr { uint16_t limit; uint32_t base; };
struct Gate { uint16_t off_lo, sel; uint8_t zero, type; uint16_t off_hi; };
static Gate g_idt[256];
alignas(8) static const uint64_t g_gdt[] = {
    0,
    0x00AF9B000000FFFF,   // 0x08 64-bit code
    0x00CF9B000000FFFF,   // 0x10 32-bit code, same selector as the loader's
    0x00CF93000000FFFF,   // 0x18 data
};

void isr_dispatch(const IsrFrame* f) {
    void (*fn)() = f->vector < kVectors ? g_handlers[f->vector] : nullptr;
    if (f->vector < 32 || !fn) {
        put("FAIL exception ");
        put_dec(f->vector);
        put(" error ");
        put_hex(f->error);
        put(" eip ");
        put_hex(f->eip);
        put("\n");
        outb(0xF4, 0xEE);
        asm volatile("lidt %0; ud2" : : "m"(TablePtr{0, 0}));   // debug exit is broken
        return;
    }
    fn();
    mmio_write(kLapic + 0xB0, 0);   // EOI
}

static void set_gate(unsigned v, const uint8_t* target) {
    uint32_t a = uint32_t(target);
    g_idt[v] = {uint16_t(a), 0x10, 0, 0x8E, uint16_t(a >> 16)};
}

void interrupts_init() {
    asm volatile("lgdt %0; ljmp $0x10,$1f; 1:\n"
                 "movl $0x18,%%eax; movl %%eax,%%ds; movl %%eax,%%es; movl %%eax,%%ss\n"
                 "movl %%eax,%%fs; movl %%eax,%%gs"
                 : : "m"(TablePtr{sizeof g_gdt - 1, uint32_t(g_gdt)}) : "eax", "memory");
    for (unsigned v = 0; v < kVectors; ++v) set_gate(v, isr_stubs + 16 * v);
    set_gate(0xFF, isr_spurious);
    asm volatile("lidt %0" : : "m"(TablePtr{sizeof g_idt - 1, uint32_t(g_idt)}) : "memory");
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);
}

bool lapic_enable() {
    uint32_t lo, hi;
    asm volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x1B));
    if (!(lo & 0x800)) asm volatile("wrmsr" : : "a"(lo | 0x800), "d"(hi), "c"(0x1B));
    mmio_write(kLapic + 0x80, 0);        // task priority: accept every vector
    mmio_write(kLapic + 0xF0, 0x1FF);    // software enable, spurious vector 0xFF
    uint32_t version = mmio_read(kLapic + 0x30);
    return (mmio_read(kLapic + 0xF0) & 0x1FF) == 0x1FF && version != 0 && version != ~0u;
}

void set_handler(uint8_t vector, void (*fn)()) { g_handlers[vector] = fn; }

static void ioapic_write(uint8_t reg, uint32_t v) {
    mmio_write(kIoApic, reg);
    mmio_write(kIoApic + 0x10, v);
}
void ioapic_route(unsigned gsi, uint8_t vector) {
    ioapic_write(uint8_t(0x11 + 2 * gsi), mmio_read(kLapic + 0x20) & 0xFF000000);
    ioapic_write(uint8_t(0x10 + 2 * gsi), vector);
}
void ioapic_mask(unsigned gsi) { ioapic_write(uint8_t(0x10 + 2 * gsi), 1u << 16); }
