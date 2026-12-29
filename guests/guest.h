#pragma once
// Helpers shared by the test guests: port I/O, MMIO, serial text, timeouts.
#include <stddef.h>
#include <stdint.h>

// The asm label avoids the PE leading-underscore convention.
int guest_main(uint32_t ram_bytes) asm("guest_main");

inline uint8_t inb(uint16_t p) { uint8_t v; asm volatile("inb %1,%0" : "=a"(v) : "Nd"(p)); return v; }
inline uint32_t inl(uint16_t p) { uint32_t v; asm volatile("inl %1,%0" : "=a"(v) : "Nd"(p)); return v; }
inline void outb(uint16_t p, uint8_t v) { asm volatile("outb %0,%1" : : "a"(v), "Nd"(p)); }
inline void outw(uint16_t p, uint16_t v) { asm volatile("outw %0,%1" : : "a"(v), "Nd"(p)); }

// Always a plain MOV: device accesses trap, and MOV is what the emulator must support.
inline uint32_t mmio_read(uint32_t addr) {
    uint32_t v;
    asm volatile("movl (%1),%0" : "=r"(v) : "r"(addr) : "memory");
    return v;
}
inline void mmio_write(uint32_t addr, uint32_t v) {
    asm volatile("movl %0,(%1)" : : "r"(v), "r"(addr) : "memory");
}

// ---- Serial output (COM1, polled) ----
inline void put_char(char c) {
    // Bounded, so a broken UART loses text instead of hanging the guest.
    for (int i = 0; i < 100000 && !(inb(0x3FD) & 0x20); ++i) {}
    outb(0x3F8, uint8_t(c));
}
inline void put(const char* s) { while (*s) put_char(*s++); }
inline void put_dec(uint32_t v) {
    char buf[11];
    int i = 10;
    buf[i] = 0;
    do buf[--i] = char('0' + v % 10); while (v /= 10);
    put(buf + i);
}
inline void put_hex(uint32_t v) {
    put("0x");
    for (int s = 28; s >= 0; s -= 4) put_char("0123456789abcdef"[(v >> s) & 15]);
}

// ---- Timeouts, from the ACPI PM timer ----
inline constexpr uint32_t kPmHz = 3579545;
inline uint32_t pm_now() { return inl(0x608); }

class Deadline {
public:
    explicit Deadline(uint32_t ms) : last_(pm_now()), limit_(ms * (kPmHz / 1000)) {}
    bool expired() {
        uint32_t now = pm_now();
        // Also expire if the timer itself is stuck, or this could wait forever.
        stuck_ = now == last_ ? stuck_ + 1 : 0;
        elapsed_ += now - last_;
        last_ = now;
        return elapsed_ >= limit_ || stuck_ > 200000;
    }
private:
    uint32_t last_, limit_, elapsed_ = 0, stuck_ = 0;
};
