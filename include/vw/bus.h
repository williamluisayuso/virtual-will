#pragma once
// Port-I/O and MMIO dispatch. Header-only. Populate fully before the VM starts.
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace vw {

// size is 1, 2 or 4 for PIO; 1, 2, 4 or 8 for MMIO. Values are zero-extended.
// Calls come from any vCPU thread, several at once. Never throw because of guest behaviour.
class PioDevice {
public:
    virtual ~PioDevice() = default;
    virtual uint32_t pio_read(uint16_t port, unsigned size) = 0;   // absolute port
    virtual void pio_write(uint16_t port, unsigned size, uint32_t value) = 0;
};

class MmioDevice {
public:
    virtual ~MmioDevice() = default;
    virtual uint64_t mmio_read(uint64_t offset, unsigned size) = 0; // region-relative
    virtual void mmio_write(uint64_t offset, unsigned size, uint64_t value) = 0;
};

// Unclaimed addresses read as all-ones and ignore writes.
class Bus {
public:
    void add_pio(uint16_t base, uint32_t len, PioDevice* d) {
        for (auto& r : pio_)
            if (base < r.base + r.len && r.base < base + len)
                throw std::logic_error("overlapping PIO ranges");
        pio_.push_back({base, len, d});
    }
    void add_mmio(uint64_t base, uint64_t len, MmioDevice* d) {
        for (auto& r : mmio_)
            if (base < r.base + r.len && r.base < base + len)
                throw std::logic_error("overlapping MMIO ranges");
        mmio_.push_back({base, len, d});
    }
    uint32_t pio_read(uint16_t port, unsigned size) {
        for (auto& r : pio_)
            if (port >= r.base && uint64_t(port) + size <= r.base + r.len)
                return r.dev->pio_read(port, size) & uint32_t(mask(size));
        return uint32_t(mask(size));
    }
    void pio_write(uint16_t port, unsigned size, uint32_t v) {
        for (auto& r : pio_)
            if (port >= r.base && uint64_t(port) + size <= r.base + r.len)
                return r.dev->pio_write(port, size, v & uint32_t(mask(size)));
    }
    uint64_t mmio_read(uint64_t gpa, unsigned size) {
        for (auto& r : mmio_)
            if (gpa >= r.base && gpa - r.base < r.len && size <= r.len - (gpa - r.base))
                return r.dev->mmio_read(gpa - r.base, size) & mask(size);
        return mask(size);
    }
    void mmio_write(uint64_t gpa, unsigned size, uint64_t v) {
        for (auto& r : mmio_)
            if (gpa >= r.base && gpa - r.base < r.len && size <= r.len - (gpa - r.base))
                return r.dev->mmio_write(gpa - r.base, size, v & mask(size));
    }

private:
    static uint64_t mask(unsigned size) { return size >= 8 ? ~0ull : (1ull << (size * 8)) - 1; }
    struct Pio { uint64_t base, len; PioDevice* dev; };
    struct Mmio { uint64_t base, len; MmioDevice* dev; };
    std::vector<Pio> pio_;
    std::vector<Mmio> mmio_;
};

}  // namespace vw
