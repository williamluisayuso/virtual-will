// 82093AA I/O APIC.
//
// set_irq(gsi, true) means "asserted" whatever polarity the guest programmed:
// the devices here have no electrical level to invert, so the polarity bit is
// only stored and read back.
//
// ApicSink::send is called with mu_ held. interfaces.h allows this (sinks never
// call back), and it keeps messages in the same order as the state changes.
#include <array>
#include <mutex>
#include "vw/layout.h"
#include "vw/platform.h"

namespace vw {
namespace {

constexpr uint64_t kVectorMask   = 0xFF;
constexpr uint64_t kLogicalDest  = 1ull << 11;
constexpr uint64_t kRemoteIrr    = 1ull << 14;
constexpr uint64_t kLevelTrigger = 1ull << 15;
constexpr uint64_t kMasked       = 1ull << 16;
// Vector, delivery mode, destination mode, polarity, trigger and mask. Delivery
// status (12) and remote IRR (14) are read-only; the rest is reserved.
constexpr uint32_t kLowWritable  = 0x1AFFF;
constexpr uint32_t kHighWritable = 0xFF000000;

constexpr uint8_t kFixed = 0, kLowestPriority = 1, kNmi = 4;
constexpr uint32_t kVersion = 0x11 | ((layout::kIoApicPins - 1) << 16);

class IoApicImpl final : public IoApic {
public:
    explicit IoApicImpl(ApicSink& sink) : sink_(sink) {
        for (auto& p : pins_) p.entry = kMasked;
    }

    void attach(Bus& bus) override {
        bus.add_mmio(layout::kIoApicBase, layout::kIoApicSize, this);
    }

    void set_irq(unsigned gsi, bool level) override {
        if (gsi >= pins_.size()) return;
        std::lock_guard lock(mu_);
        Pin& p = pins_[gsi];
        const bool rising = level && !p.asserted;
        p.asserted = level;
        if (is_level(p.entry))
            service_level(p);
        else if (rising && !(p.entry & kMasked))
            send(p.entry);  // an edge on a masked pin is lost, as the datasheet says
    }

    void on_eoi(uint8_t vector) override {
        std::lock_guard lock(mu_);
        for (Pin& p : pins_) {
            if (!(p.entry & kRemoteIrr) || (p.entry & kVectorMask) != vector) continue;
            p.entry &= ~kRemoteIrr;
            service_level(p);  // the device may still want attention
        }
    }

    // Registers are 32 bits wide at offsets 0 and 0x10. Other sizes and
    // alignments act on whichever register bytes they cover.
    uint64_t mmio_read(uint64_t offset, unsigned size) override {
        std::lock_guard lock(mu_);
        const uint32_t window = read_reg(select_);
        uint64_t v = 0;
        for (unsigned i = 0; i < size && i < 8; ++i) {
            const uint64_t at = offset + i;
            uint64_t byte = 0;
            if (at == 0) byte = select_;
            else if (at >= 0x10 && at < 0x14) byte = (window >> ((at - 0x10) * 8)) & 0xFF;
            v |= byte << (i * 8);
        }
        return v;
    }

    void mmio_write(uint64_t offset, unsigned size, uint64_t value) override {
        std::lock_guard lock(mu_);
        uint32_t data = 0, mask = 0;
        for (unsigned i = 0; i < size && i < 8; ++i) {
            const uint64_t at = offset + i;
            const uint8_t byte = uint8_t(value >> (i * 8));
            if (at == 0) {
                select_ = byte;
            } else if (at >= 0x10 && at < 0x14) {
                const unsigned shift = unsigned(at - 0x10) * 8;
                data |= uint32_t(byte) << shift;
                mask |= 0xFFu << shift;
            }
        }
        if (mask) write_reg(select_, (read_reg(select_) & ~mask) | data);
    }

private:
    struct Pin {
        uint64_t entry = 0;
        bool asserted = false;
    };

    static uint8_t mode_of(uint64_t entry) { return (entry >> 8) & 7; }

    // NMI is edge-triggered whatever the trigger bit says: it has no EOI, so a
    // remote IRR would never clear.
    static bool is_level(uint64_t entry) {
        return (entry & kLevelTrigger) &&
               (mode_of(entry) == kFixed || mode_of(entry) == kLowestPriority);
    }

    // Returns false if the entry cannot be delivered.
    bool send(uint64_t entry) {
        ApicMessage m;
        m.delivery_mode = mode_of(entry);
        if (m.delivery_mode == kFixed || m.delivery_mode == kLowestPriority) {
            m.vector = uint8_t(entry & kVectorMask);
            if (m.vector < 16) return false;  // illegal in the local APIC
        } else if (m.delivery_mode != kNmi) {
            return false;  // SMI, INIT and ExtINT have no use in this machine
        }                  // NMI ignores the vector field, so it stays 0
        m.logical_dest = (entry & kLogicalDest) != 0;
        m.level = is_level(entry);
        m.destination = uint8_t(entry >> 56);
        sink_.send(m);
        return true;
    }

    void service_level(Pin& p) {
        if (p.asserted && is_level(p.entry) && !(p.entry & (kMasked | kRemoteIrr)) &&
            send(p.entry))
            p.entry |= kRemoteIrr;
    }

    uint32_t read_reg(uint8_t index) const {
        switch (index) {
            case 0: return id_;
            case 1: return kVersion;
            case 2: return arbitration_;
        }
        const unsigned pin = (index - 0x10u) / 2;
        if (index < 0x10 || pin >= pins_.size()) return 0;
        return uint32_t(pins_[pin].entry >> ((index & 1) ? 32 : 0));
    }

    void write_reg(uint8_t index, uint32_t v) {
        if (index == 0) {
            id_ = arbitration_ = v & 0x0F000000;  // writing the ID loads both
            return;
        }
        const unsigned pin = (index - 0x10u) / 2;
        if (index < 0x10 || pin >= pins_.size()) return;
        Pin& p = pins_[pin];
        if (index & 1) {
            p.entry = (p.entry & 0xFFFFFFFF) | uint64_t(v & kHighWritable) << 32;
            return;
        }
        p.entry = (p.entry & ~uint64_t(kLowWritable)) | (v & kLowWritable);
        // Linux clears a stuck remote IRR on this IOAPIC version by switching
        // the pin to edge and back.
        if (!is_level(p.entry)) p.entry &= ~kRemoteIrr;
        service_level(p);  // unmasked while asserted
    }

    ApicSink& sink_;
    std::mutex mu_;
    std::array<Pin, layout::kIoApicPins> pins_;
    uint32_t id_ = uint32_t(layout::kIoApicId) << 24;
    uint32_t arbitration_ = uint32_t(layout::kIoApicId) << 24;
    uint8_t select_ = 0;
};

}  // namespace

std::unique_ptr<IoApic> IoApic::create(ApicSink& sink) {
    return std::make_unique<IoApicImpl>(sink);
}

}  // namespace vw
