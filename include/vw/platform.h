#pragma once
// Legacy PC platform devices. Component: src/platform.
#include <memory>
#include "vw/bus.h"
#include "vw/interfaces.h"

namespace vw {

// attach() registers the device's own ports / MMIO on the bus.
class IoApic : public IrqLines, public EoiListener, public MmioDevice {
public:
    static std::unique_ptr<IoApic> create(ApicSink& sink);
    virtual void attach(Bus& bus) = 0;
};

// Everything else: 8259 PIC pair (register model only, never delivers), 8254
// PIT with port 0x61, CMOS/RTC, PM1a/PM timer power-off, reset ports, debug exit.
class LegacyPlatform {
public:
    virtual ~LegacyPlatform() = default;   // joins timer threads
    static std::unique_ptr<LegacyPlatform> create(IrqLines& irq, VmControl& ctl,
                                                  uint64_t ram_size);
    virtual void attach(Bus& bus) = 0;
    virtual void start() = 0;              // start timer threads
    virtual void stop() = 0;               // idempotent; no IRQs after it returns
};

}  // namespace vw
