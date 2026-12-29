#pragma once
#include "guest.h"

struct LongModeArgs {   // offsets are used by longmode.S
    uint32_t cr3;
    uint32_t efer;
    uint64_t a, b;
    uint64_t mul_lo, mul_hi, rolled_sum;
    uint32_t mmio_addr, mmio_value;
};
static_assert(offsetof(LongModeArgs, a) == 8 && offsetof(LongModeArgs, mul_lo) == 24 &&
              offsetof(LongModeArgs, rolled_sum) == 40 && offsetof(LongModeArgs, mmio_value) == 52);
void long_mode_run(LongModeArgs*) asm("long_mode_run");
