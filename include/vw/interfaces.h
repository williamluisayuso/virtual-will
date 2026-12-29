#pragma once
// Small interfaces that connect components without them knowing each other.
//
// LOCKING: a device may call IrqLines while holding its own lock. IrqLines and
// ApicSink implementations must never call back into devices, except that the
// IOAPIC calls ApicSink. VmControl methods only set state and wake the vCPU.
#include <cstdint>
#include <cstddef>

namespace vw {

// Implemented by the IOAPIC. Thread-safe. GSI = IOAPIC pin.
class IrqLines {
public:
    virtual ~IrqLines() = default;
    virtual void set_irq(unsigned gsi, bool level) = 0;
};

struct ApicMessage {
    uint8_t vector = 0;
    uint8_t delivery_mode = 0;  // IOAPIC encoding: 0 fixed, 1 lowest priority, 4 NMI
    bool logical_dest = false;
    bool level = false;         // trigger mode
    uint8_t destination = 0;
};

// Implemented by the hypervisor core. Thread-safe.
class ApicSink {
public:
    virtual ~ApicSink() = default;
    virtual void send(const ApicMessage& msg) = 0;
};

// Implemented by the IOAPIC. The core calls it on a level-triggered EOI.
class EoiListener {
public:
    virtual ~EoiListener() = default;
    virtual void on_eoi(uint8_t vector) = 0;
};

// Implemented by the hypervisor core. Thread-safe; first call wins.
class VmControl {
public:
    virtual ~VmControl() = default;
    virtual void request_stop(int exit_code) = 0;
    virtual void request_reset() = 0;   // the guest asked for a restart
};

// Byte output from the guest's serial port. Implemented by the console.
class CharSink {
public:
    virtual ~CharSink() = default;
    virtual void put(const uint8_t* data, size_t len) = 0;
};

// Programs on this PC that connect to 127.0.0.1:host reach the guest's TCP port.
struct PortForward {
    uint16_t host, guest;
};

// Ethernet frames sent by the guest. Implemented by the user-mode network.
// Thread-safe, and must not call back into the network card.
class FrameSink {
public:
    virtual ~FrameSink() = default;
    virtual void transmit(const uint8_t* frame, size_t len) = 0;
};

}  // namespace vw
