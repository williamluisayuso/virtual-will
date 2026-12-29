#include "vw/memory.h"

#include <windows.h>

#include <stdexcept>

#include "vw/layout.h"

namespace vw {

GuestMemory::GuestMemory(uint64_t size) : size_(size) {
    if (size == 0 || size % 4096 != 0 || size > layout::kMaxRam)
        throw std::runtime_error("invalid guest memory size");
    base_ = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!base_)
        throw std::runtime_error("could not allocate guest memory; try a smaller --memory value");
}

GuestMemory::~GuestMemory() { VirtualFree(base_, 0, MEM_RELEASE); }

}  // namespace vw
