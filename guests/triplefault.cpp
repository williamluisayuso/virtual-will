// Triple faults on purpose, to test how the host reports it.
#include "guest.h"

int guest_main(uint32_t) {
    put("Triple faulting on purpose\n");
    struct [[gnu::packed]] { uint16_t limit; uint32_t base; } idt{0, 0};
    // With an empty IDT, #UD cannot be delivered, nor #DF: shutdown.
    asm volatile("lidt %0; ud2" : : "m"(idt));
    return 1;
}
