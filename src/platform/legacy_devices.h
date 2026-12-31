#pragma once
// Internal to src/platform: the devices that make up LegacyPlatform.
#include <windows.h>
#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include "vw/bus.h"
#include "vw/interfaces.h"

namespace vw::platform {

// Counts at any frequency since construction, from QueryPerformanceCounter.
class Clock {
public:
    Clock() {
        LARGE_INTEGER v;
        QueryPerformanceFrequency(&v);
        freq_ = uint64_t(v.QuadPart);
        QueryPerformanceCounter(&v);
        start_ = uint64_t(v.QuadPart);
    }
    uint64_t ticks(uint64_t hz) const {
        LARGE_INTEGER v;
        QueryPerformanceCounter(&v);
        const uint64_t d = uint64_t(v.QuadPart) - start_;
        // Whole seconds and remainder apart, so the product cannot overflow.
        return d / freq_ * hz + d % freq_ * hz / freq_;
    }

private:
    uint64_t freq_, start_;
};

// ISA devices are 8 bits wide: the bus splits wider accesses into bytes at
// consecutive ports. The lock lets several vCPUs use a device at once.
class BytePio : public PioDevice {
public:
    uint32_t pio_read(uint16_t port, unsigned size) final {
        std::lock_guard lock(port_mutex_);
        uint32_t v = 0;
        for (unsigned i = 0; i < size && i < 4; ++i)
            v |= uint32_t(read8(uint16_t(port + i))) << (i * 8);
        return v;
    }
    void pio_write(uint16_t port, unsigned size, uint32_t value) final {
        std::lock_guard lock(port_mutex_);
        for (unsigned i = 0; i < size && i < 4; ++i)
            write8(uint16_t(port + i), uint8_t(value >> (i * 8)));
    }

protected:
    virtual uint8_t read8(uint16_t port) = 0;
    virtual void write8(uint16_t port, uint8_t v) = 0;

private:
    std::mutex port_mutex_;
};

// 8259 pair and ELCR. Registers only: interrupts go through the IOAPIC.
class Pic final : public BytePio {
public:
    void attach(Bus& bus);

private:
    struct Chip {
        uint8_t imr = 0xFF;
        uint8_t next_icw = 0;       // 2, 3 or 4 while initializing, else 0
        bool single = false;
        bool needs_icw4 = false;
    };
    uint8_t read8(uint16_t port) override;
    void write8(uint16_t port, uint8_t v) override;
    std::array<Chip, 2> chips_;
    std::array<uint8_t, 2> elcr_{};
};

// One 8254 counter. The state is a start time; everything is derived from it.
// Times are PIT clock ticks.
class PitChannel {
public:
    void control(uint8_t v);        // access, mode and BCD bits of a control word
    void write(uint8_t v, uint64_t now);
    uint8_t read(uint64_t now);
    void latch_count(uint64_t now);
    void latch_status(uint64_t now);
    void set_gate(bool gate, uint64_t now);
    bool gate() const { return gate_; }
    bool out(uint64_t now) const;

    // For interrupts (channel 0).
    bool running() const { return loaded_ && counting_; }
    bool periodic() const { return mode_ == 2 || mode_ == 3; }
    bool one_shot() const { return mode_ == 0 || mode_ == 4; }
    uint64_t start() const { return start_; }
    uint32_t period() const { return n_; }

private:
    void load(uint16_t raw, uint64_t now);
    uint64_t elapsed(uint64_t now) const { return counting_ ? now - start_ : frozen_; }
    uint16_t count(uint64_t now) const;

    uint8_t mode_ = 0;
    uint8_t access_ = 3;            // 1 low byte, 2 high byte, 3 low then high
    bool bcd_ = false;
    bool gate_ = true;
    bool loaded_ = false;           // a count was written since the control word
    bool counting_ = false;
    bool write_high_ = false;       // next byte of a two-byte access
    bool read_high_ = false;
    uint8_t low_byte_ = 0;
    uint32_t reload_ = 0x10000;     // last count written
    uint32_t n_ = 0x10000;          // count in use, never 0
    uint64_t start_ = 0;
    uint64_t frozen_ = 0;           // elapsed ticks while not counting
    std::optional<uint16_t> latched_count_;
    std::optional<uint8_t> latched_status_;
};

// 8254 at 0x40-0x43 and system control port B at 0x61.
class Pit final : public BytePio {
public:
    explicit Pit(IrqLines& irq);    // throws std::runtime_error
    ~Pit() override { stop(); }
    void attach(Bus& bus);
    void start();
    void stop();

private:
    struct CloseHandleFn { void operator()(HANDLE h) const { CloseHandle(h); } };
    using Handle = std::unique_ptr<void, CloseHandleFn>;

    uint8_t read8(uint16_t port) override;
    void write8(uint16_t port, uint8_t v) override;
    void run();
    std::optional<uint64_t> deadline() const;
    void fire(uint64_t now);

    IrqLines& irq_;
    const Clock clock_;
    Handle timer_, wake_;

    std::mutex mu_;                 // guards everything below, up to quit_
    std::array<PitChannel, 3> ch_;
    uint8_t port61_ = 0;            // bits 0-3 as written
    uint64_t next_tick_ = 1;        // periodic: next expiry to deliver, from start
    bool shot_done_ = false;        // one-shot: already delivered
    std::optional<uint64_t> last_fire_;
    uint64_t thread_wakes_at_ = 0;
    bool quit_ = false;

    std::mutex lifecycle_;          // serializes start() and stop()
    std::thread thread_;
};

class Rtc final : public BytePio {
public:
    explicit Rtc(uint64_t ram_size);
    void attach(Bus& bus);

private:
    uint8_t read8(uint16_t port) override;
    void write8(uint16_t port, uint8_t v) override;
    uint8_t read_cmos();
    uint8_t encode(unsigned v) const;
    uint8_t index_ = 0;
    uint64_t flags_read_second_;
    std::array<uint8_t, 128> ram_{};
};

// ACPI PM1a event and control registers.
class Pm1 final : public BytePio {
public:
    explicit Pm1(VmControl& ctl) : ctl_(ctl) {}
    void attach(Bus& bus);

private:
    uint8_t read8(uint16_t port) override;
    void write8(uint16_t port, uint8_t v) override;
    VmControl& ctl_;
    uint16_t enable_ = 0;
    uint16_t control_ = 0;
};

class PmTimer final : public PioDevice {
public:
    void attach(Bus& bus);
    uint32_t pio_read(uint16_t port, unsigned size) override;
    void pio_write(uint16_t, unsigned, uint32_t) override {}

private:
    const Clock clock_;
};

// Keyboard controller stub, port 0xCF9 and the debug exit port.
class ResetPorts final : public BytePio {
public:
    explicit ResetPorts(VmControl& ctl) : ctl_(ctl) {}
    void attach(Bus& bus);

private:
    uint8_t read8(uint16_t port) override;
    void write8(uint16_t port, uint8_t v) override;
    VmControl& ctl_;
    uint8_t cf9_ = 0;
};

}  // namespace vw::platform
