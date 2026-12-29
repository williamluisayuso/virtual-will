#include <algorithm>
#include <stdexcept>
#include "legacy_devices.h"
#include "vw/layout.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace vw::platform {
namespace {

constexpr uint64_t kPitHz = 1193182;
// Shortest time between two interrupts, about 250 us. It bounds the host load
// when a guest programs a tiny count.
constexpr uint64_t kMinSpacing = kPitHz / 4000;
// Missed periodic interrupts are made up for at most this much time. After a
// host sleep the rest are dropped.
constexpr uint64_t kMaxBacklog = kPitHz / 10;
// DRAM refresh period on a PC/AT; port 0x61 bit 4 toggles at this rate.
constexpr uint64_t kRefreshTicks = 18;

}  // namespace

// ---- One counter -----------------------------------------------------------

void PitChannel::control(uint8_t v) {
    access_ = (v >> 4) & 3;
    mode_ = (v >> 1) & 7;
    if (mode_ > 5) mode_ -= 4;  // 6 and 7 are aliases of 2 and 3
    bcd_ = v & 1;
    loaded_ = counting_ = false;
    write_high_ = read_high_ = false;
    frozen_ = 0;
    latched_count_.reset();
    latched_status_.reset();
}

void PitChannel::write(uint8_t v, uint64_t now) {
    switch (access_) {
        case 1: load(v, now); return;
        case 2: load(uint16_t(v << 8), now); return;
    }
    if (!write_high_) {
        low_byte_ = v;
        // In mode 0 the first byte stops the count until the second arrives.
        if (mode_ == 0) loaded_ = counting_ = false;
    } else {
        load(uint16_t(low_byte_ | v << 8), now);
    }
    write_high_ = !write_high_;
}

// Hardware applies a new count in modes 2 and 3 at the end of the current
// period. Here it restarts the period at once, which only shifts the phase.
void PitChannel::load(uint16_t raw, uint64_t now) {
    uint32_t v = raw;
    if (bcd_)
        v = (raw & 15) + (raw >> 4 & 15) * 10 + (raw >> 8 & 15) * 100 + (raw >> 12) * 1000;
    reload_ = v ? v : bcd_ ? 10000 : 0x10000;
    loaded_ = true;
    if (mode_ == 1 || mode_ == 5) {  // these wait for a rising gate
        if (!counting_) n_ = reload_;
        return;
    }
    n_ = reload_;
    frozen_ = 0;
    start_ = now;
    counting_ = gate_;
}

void PitChannel::set_gate(bool gate, uint64_t now) {
    if (gate == gate_) return;
    gate_ = gate;
    if (!loaded_) return;
    if (mode_ == 0 || mode_ == 4) {  // the gate pauses the count
        if (gate) start_ = now - frozen_;
        else frozen_ = now - start_;
        counting_ = gate;
    } else if (gate) {               // a rising gate restarts the count
        n_ = reload_;
        start_ = now;
        counting_ = true;
    } else if (periodic()) {
        frozen_ = now - start_;
        counting_ = false;
    }
}

bool PitChannel::out(uint64_t now) const {
    if (!loaded_) return mode_ != 0;
    const uint64_t e = elapsed(now);
    switch (mode_) {
        case 0: return e >= n_;
        case 1: return !counting_ || e >= n_;
        case 2: return !counting_ || e % n_ != n_ - 1;
        case 3: return !counting_ || e % n_ < (n_ + 1) / 2;
        default: return e != n_;  // 4 and 5: low for one clock
    }
}

uint16_t PitChannel::count(uint64_t now) const {
    if (!loaded_) return 0;
    const uint32_t modulus = bcd_ ? 10000 : 0x10000;
    const uint64_t e = elapsed(now);
    uint32_t c;
    if (mode_ == 2) c = n_ - uint32_t(e % n_);
    else if (mode_ == 3) c = (n_ - uint32_t(e % n_ * 2 % n_)) & ~1u;  // counts by two
    else c = n_ + modulus - uint32_t(e % modulus);  // keeps going after expiry
    c %= modulus;
    if (bcd_) c = c % 10 | (c / 10 % 10) << 4 | (c / 100 % 10) << 8 | (c / 1000) << 12;
    return uint16_t(c);
}

void PitChannel::latch_count(uint64_t now) {
    if (!latched_count_) latched_count_ = count(now);  // the first latch holds
}

void PitChannel::latch_status(uint64_t now) {
    if (!latched_status_)
        latched_status_ = uint8_t(out(now) << 7 | !loaded_ << 6 | access_ << 4 |
                                  mode_ << 1 | uint8_t(bcd_));
}

uint8_t PitChannel::read(uint64_t now) {
    if (latched_status_) {
        const uint8_t v = *latched_status_;
        latched_status_.reset();
        return v;
    }
    const uint16_t c = latched_count_ ? *latched_count_ : count(now);
    const bool high = access_ == 2 || (access_ == 3 && read_high_);
    if (access_ == 3) read_high_ = !read_high_;
    if (access_ != 3 || high) latched_count_.reset();  // fully read
    return uint8_t(high ? c >> 8 : c);
}

// ---- The chip ----------------------------------------------------------------

Pit::Pit(IrqLines& irq) : irq_(irq) {
    timer_.reset(CreateWaitableTimerExW(nullptr, nullptr,
                                        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_ALL_ACCESS));
    if (!timer_)  // before Windows 10 1803
        timer_.reset(CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS));
    wake_.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!timer_ || !wake_) throw std::runtime_error("cannot create the PIT timer");
    ch_[2].set_gate(false, 0);  // follows port 0x61 bit 0
}

void Pit::attach(Bus& bus) {
    bus.add_pio(0x40, 4, this);
    bus.add_pio(0x61, 1, this);
}

uint8_t Pit::read8(uint16_t port) {
    std::lock_guard lock(mu_);
    const uint64_t now = clock_.ticks(kPitHz);
    if (port == 0x61)
        return uint8_t(port61_ | (now / kRefreshTicks & 1) << 4 | ch_[2].out(now) << 5);
    if (port == 0x43) return 0xFF;  // write-only
    return ch_[port & 3].read(now);
}

void Pit::write8(uint16_t port, uint8_t v) {
    std::lock_guard lock(mu_);
    const uint64_t now = clock_.ticks(kPitHz);
    if (port == 0x61) {
        port61_ = v & 0x0F;
        ch_[2].set_gate(v & 1, now);
        return;
    }
    if (port != 0x43) {
        const unsigned i = port & 3;
        ch_[i].write(v, now);
        if (i == 0) {
            next_tick_ = 1;
            shot_done_ = false;
            // Later deadlines need no wake-up: the thread looks again anyway.
            const auto d = deadline();
            if (d && *d < thread_wakes_at_) SetEvent(wake_.get());
        }
        return;
    }
    const unsigned select = v >> 6;
    if (select == 3) {  // read-back; the latch bits are active low
        for (unsigned i = 0; i < 3; ++i) {
            if (!(v & (2u << i))) continue;
            if (!(v & 0x20)) ch_[i].latch_count(now);
            if (!(v & 0x10)) ch_[i].latch_status(now);
        }
    } else if (!(v & 0x30)) {
        ch_[select].latch_count(now);
    } else {
        ch_[select].control(v);
    }
}

// When channel 0 should interrupt next, if at all.
std::optional<uint64_t> Pit::deadline() const {
    const PitChannel& c = ch_[0];
    if (!c.running()) return std::nullopt;
    uint64_t at, spacing = kMinSpacing;
    if (c.periodic()) {
        at = c.start() + next_tick_ * c.period();
        // Late ticks are made up with gaps, as back to back they would merge into
        // one in the local APIC. Windows wakes us on a 0.5 ms grid, so at 1000 Hz
        // a gap of half a period would round up to a whole one and never catch up.
        spacing = std::max<uint64_t>(spacing, c.period() / 4);
    } else if (c.one_shot() && !shot_done_) {
        at = c.start() + c.period();
    } else {
        return std::nullopt;
    }
    return last_fire_ ? std::max(at, *last_fire_ + spacing) : at;
}

void Pit::fire(uint64_t now) {
    const PitChannel& c = ch_[0];
    last_fire_ = now;
    if (c.periodic()) {
        const uint64_t due = (now - c.start()) / c.period();
        const uint64_t keep = std::max<uint64_t>(1, kMaxBacklog / c.period());
        ++next_tick_;
        if (due > keep) next_tick_ = std::max(next_tick_, due - keep + 1);
    } else {
        shot_done_ = true;
    }
    // The pin is edge-triggered, so a pulse stands for the rising edge of OUT.
    irq_.set_irq(layout::kGsiPit, true);
    irq_.set_irq(layout::kGsiPit, false);
}

void Pit::run() {
    // The vCPU thread may keep the host busy; this one does very little work.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    std::unique_lock lock(mu_);
    while (!quit_) {
        const uint64_t now = clock_.ticks(kPitHz);
        const auto d = deadline();
        if (d && *d <= now) {
            fire(now);
            continue;
        }
        thread_wakes_at_ = d ? *d : UINT64_MAX;
        HANDLE handles[] = {wake_.get(), timer_.get()};
        DWORD count = 1, timeout = INFINITE;
        if (d) {
            const uint64_t units = (*d - now) * 10'000'000 / kPitHz + 1;  // 100 ns
            LARGE_INTEGER due;
            due.QuadPart = -int64_t(units);
            count = 2;
            // The timeout is only a safety net if the timer cannot be set.
            timeout = SetWaitableTimer(timer_.get(), &due, 0, nullptr, nullptr, FALSE)
                          ? DWORD(units / 10'000 + 100) : DWORD(units / 10'000 + 1);
        }
        lock.unlock();
        WaitForMultipleObjects(count, handles, FALSE, timeout);
        lock.lock();
    }
}

void Pit::start() {
    std::lock_guard life(lifecycle_);
    if (thread_.joinable()) return;
    {
        std::lock_guard lock(mu_);
        quit_ = false;
    }
    thread_ = std::thread([this] { run(); });
}

void Pit::stop() {
    std::lock_guard life(lifecycle_);
    if (!thread_.joinable()) return;
    {
        std::lock_guard lock(mu_);
        quit_ = true;
    }
    SetEvent(wake_.get());
    thread_.join();
}

}  // namespace vw::platform
