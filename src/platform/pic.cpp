#include "legacy_devices.h"

namespace vw::platform {

void Pic::attach(Bus& bus) {
    bus.add_pio(0x20, 2, this);
    bus.add_pio(0xA0, 2, this);
    bus.add_pio(0x4D0, 2, this);
}

uint8_t Pic::read8(uint16_t port) {
    if (port >= 0x4D0) return elcr_[port & 1];
    const Chip& c = chips_[port >= 0xA0];
    // Port 0 gives IRR, ISR or a poll result. No interrupt is ever pending or
    // in service, so all three are 0.
    return (port & 1) ? c.imr : 0;
}

void Pic::write8(uint16_t port, uint8_t v) {
    if (port >= 0x4D0) {
        // IRQ 0, 1, 2, 8 and 13 are always edge-triggered.
        elcr_[port & 1] = v & ((port & 1) ? 0xDE : 0xF8);
        return;
    }
    Chip& c = chips_[port >= 0xA0];
    if (!(port & 1)) {
        if (v & 0x10) {  // ICW1 starts initialization and clears the mask
            c.imr = 0;
            c.needs_icw4 = v & 1;
            c.single = v & 2;
            c.next_icw = 2;
        }
        return;  // OCW2 (EOI) and OCW3 change nothing visible here
    }
    switch (c.next_icw) {
        case 2: c.next_icw = !c.single ? 3 : c.needs_icw4 ? 4 : 0; break;
        case 3: c.next_icw = c.needs_icw4 ? 4 : 0; break;
        case 4: c.next_icw = 0; break;
        default: c.imr = v; break;  // OCW1
    }
}

}  // namespace vw::platform
