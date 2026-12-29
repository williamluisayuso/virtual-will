#pragma once
// Interrupt setup shared by selftest and echo.
#include "guest.h"

// Vectors 0-31 are CPU exceptions: they print "FAIL exception ..." and exit.
inline constexpr unsigned kVectors = 64;
inline constexpr uint8_t kVecPit = 0x30, kVecCom1 = 0x34, kVecVirtio = 0x35, kVecApicTimer = 0x3E;

inline constexpr uint32_t kLapic = 0xFEE00000, kIoApic = 0xFEC00000;

// Loads our GDT (0x08 = 64-bit code, 0x10 = 32-bit code, 0x18 = data) and IDT,
// and masks the legacy PICs. Interrupts stay off.
void interrupts_init();
// Turns on the local APIC. Returns whether it reads back as enabled.
bool lapic_enable();
void set_handler(uint8_t vector, void (*fn)());   // EOI is sent after fn returns
// Edge-triggered, active high, fixed delivery to this CPU.
void ioapic_route(unsigned gsi, uint8_t vector);
void ioapic_mask(unsigned gsi);
