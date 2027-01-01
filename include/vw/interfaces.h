#pragma once
// Small interfaces that connect components without them knowing each other.
//
// LOCKING: a device may call IrqLines while holding its own lock. IrqLines and
// ApicSink implementations must never call back into devices, except that the
// IOAPIC calls ApicSink. VmControl methods only set state and wake the vCPUs.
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

// The guest's screen. Implemented by the window. Thread-safe, and must not call
// back into devices. Pixels are 0xAARRGGBB; the screen ignores alpha.
class Screen {
public:
    virtual ~Screen() = default;
    virtual void set_mode(uint32_t width, uint32_t height) = 0;   // 0, 0: switched off
    // Copies a width x height block to (x, y). stride is in pixels. The caller
    // guarantees that it lies inside the current mode.
    virtual void update(uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                        const uint32_t* pixels, size_t stride) = 0;
    // 64 x 64 pixels with premultiplied alpha; null hides the pointer.
    virtual void set_pointer(const uint32_t* pixels, uint32_t hot_x, uint32_t hot_y) = 0;
};

// Sound is 16-bit stereo; a frame is one sample for each side.
inline constexpr unsigned kSoundRate = 48000, kSoundChannels = 2;

// Where sound comes from. Implemented by the sound card. Thread-safe.
class SoundSource {
public:
    virtual ~SoundSource() = default;
    // Fills all of out, with silence if there is nothing else. queued: frames that will
    // be heard before these. False if nothing is playing at the moment.
    virtual bool pull(int16_t* out, size_t frames, size_t queued) = 0;
};

// What plays it. Thread-safe, and must not call back into the sound card from wake().
class SoundOut {
public:
    virtual ~SoundOut() = default;
    // There is something to play. Calls pull() as soon as it is ready for it, and then
    // at a steady pace for as long as that returns true.
    virtual void wake() = 0;
};

// One Linux input event (see evdev.h).
struct InputEvent {
    uint16_t type, code;
    int32_t value;
};

}  // namespace vw
