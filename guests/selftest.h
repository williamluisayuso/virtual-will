#pragma once
// Shared between selftest.cpp and virtio.cpp.
#include "interrupts.h"

bool check(const char* name, bool ok);   // prints PASS or FAIL, counts, returns ok
void skip(const char* name, const char* why);

// Waits until done() is true, halting between interrupts when that is safe.
// Returns false if ms passed first.
bool wait_for(bool (*done)(), uint32_t ms);

void test_virtio_blk();
