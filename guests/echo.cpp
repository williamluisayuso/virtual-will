// Echoes serial input from the COM1 receive interrupt. "q" powers off via ACPI.
#include "interrupts.h"

static void power_off() {
    put("\nPowering off\n");
    outw(0x604, (5 << 10) | (1 << 13));   // PM1a_CNT: SLP_TYP = S5, SLP_EN
    // Not reached if ACPI power-off works; exit with a distinct code instead of hanging.
    for (Deadline d(1000); !d.expired();) {}
    outb(0xF4, 0xAC);
}

static void on_serial() {
    // The interrupt is edge-triggered, so drain everything or no new edge comes.
    for (;;) {
        uint8_t lsr = inb(0x3FD);
        if (!(lsr & 1) || lsr == 0xFF) return;
        char c = char(inb(0x3F8));
        if (c == 'q') return power_off();
        put_char(c);
        if (c == '\r') put_char('\n');   // Enter on a raw terminal sends only CR
    }
}

int guest_main(uint32_t) {
    interrupts_init();
    if (!lapic_enable()) {
        put("Local APIC unavailable\n");
        return 1;
    }
    set_handler(kVecCom1, on_serial);
    ioapic_route(4, kVecCom1);
    put("Echo ready. Type q to power off.\n");
    // FCR is left alone: enabling the FIFO would discard input that is already waiting.
    outb(0x3FB, 0x03);   // 8N1, DLAB off
    outb(0x3FC, 0x0B);   // DTR, RTS, OUT2 (gates the interrupt line)
    outb(0x3F9, 0x01);   // receive interrupt
    for (;;) asm volatile("sti; hlt");
}
