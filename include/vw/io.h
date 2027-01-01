#pragma once
// Serial port and virtio disk, network card, screen, keyboard, tablet and sound card. Component: src/io.
#include <memory>
#include <string>
#include "vw/bus.h"
#include "vw/interfaces.h"
#include "vw/memory.h"

namespace vw {

class Serial : public PioDevice {   // 16550A at layout::kCom1
public:
    static std::unique_ptr<Serial> create(IrqLines& irq, CharSink& out);
    virtual void attach(Bus& bus) = 0;
    // Host input to the guest. Thread-safe; queues what the FIFO cannot hold.
    virtual void receive(const uint8_t* data, size_t len) = 0;
};

class VirtioBlk : public MmioDevice {   // virtio-mmio v2 at layout::kVirtioBlkBase
public:
    // Raw image; size must be a non-zero multiple of 512. Never grows the file.
    // Throws std::runtime_error if it cannot be opened. path is UTF-8.
    static std::unique_ptr<VirtioBlk> create(GuestMemory& mem, IrqLines& irq,
                                             const std::string& path, bool read_only);
    virtual void attach(Bus& bus) = 0;
};

class VirtioNet : public MmioDevice {   // virtio-mmio v2 at layout::kVirtioNetBase
public:
    static std::unique_ptr<VirtioNet> create(GuestMemory& mem, IrqLines& irq, FrameSink& out);
    virtual void attach(Bus& bus) = 0;
    // A frame for the guest. Thread-safe; dropped if the guest cannot take it.
    virtual void receive(const uint8_t* frame, size_t len) = 0;
};

class VirtioGpu : public MmioDevice {   // 2D only, at layout::kVirtioGpuBase
public:
    static std::unique_ptr<VirtioGpu> create(GuestMemory& mem, IrqLines& irq, Screen& screen);
    virtual void attach(Bus& bus) = 0;
};

// The tablet is a mouse that reports absolute positions, so that the pointer can
// move in and out of the window freely.
class VirtioInput : public MmioDevice {
public:
    enum class Kind { Keyboard, Tablet };   // at layout::kKeyboardBase or kTabletBase
    static std::unique_ptr<VirtioInput> create(GuestMemory& mem, IrqLines& irq, Kind kind);
    virtual void attach(Bus& bus) = 0;
    // Things that happened at the same moment. Thread-safe; dropped if the guest
    // is not listening.
    virtual void send(const InputEvent* events, size_t count) = 0;
};

// Output only: the guest cannot use this PC's microphone.
class VirtioSnd : public MmioDevice, public SoundSource {   // at layout::kSoundBase
public:
    static std::unique_ptr<VirtioSnd> create(GuestMemory& mem, IrqLines& irq, SoundOut& out);
    virtual void attach(Bus& bus) = 0;
};

}  // namespace vw
