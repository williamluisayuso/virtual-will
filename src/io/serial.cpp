// 16550A UART at COM1.
//
// Threads: the vCPU does register access, a host input thread calls receive(),
// and a private writer thread feeds the CharSink so that a slow terminal never
// blocks the vCPU. One mutex guards all state; the sink is called without it.
//
// Host input that does not fit the 16-byte FIFO waits in a kHostQueue-byte queue.
// When that is full the newest bytes are dropped and the guest sees an overrun
// (LSR.OE), as with a real line that is not read fast enough.
//
// Guest output is buffered up to kTxSoft bytes. Beyond that LSR.THRE stays clear
// until the sink catches up, which is ordinary UART back-pressure: the guest can
// lose bytes it sends without checking THRE, but the vCPU is never blocked.
#include "vw/io.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>
#include "vw/layout.h"

namespace vw {
namespace {

constexpr size_t kFifo = 16;
constexpr size_t kHostQueue = 64 * 1024;
constexpr size_t kTxSoft = 64 * 1024;       // THRE goes away here...
constexpr size_t kTxHard = kTxSoft + kFifo; // ...but a full FIFO burst still fits

enum : uint8_t {
    IER_RDI = 0x01, IER_THRI = 0x02, IER_RLSI = 0x04, IER_MSI = 0x08,
    IIR_MSI = 0x00, IIR_NONE = 0x01, IIR_THRI = 0x02, IIR_RDI = 0x04, IIR_RLSI = 0x06,
    IIR_TIMEOUT = 0x0C, IIR_FIFO = 0xC0,
    FCR_ENABLE = 0x01, FCR_CLEAR_RX = 0x02,
    LCR_DLAB = 0x80,
    MCR_DTR = 0x01, MCR_RTS = 0x02, MCR_OUT1 = 0x04, MCR_OUT2 = 0x08, MCR_LOOP = 0x10,
    LSR_DR = 0x01, LSR_OE = 0x02, LSR_THRE = 0x20, LSR_TEMT = 0x40,
    MSR_DCTS = 0x01, MSR_DDSR = 0x02, MSR_TERI = 0x04, MSR_DDCD = 0x08,
    MSR_CTS = 0x10, MSR_DSR = 0x20, MSR_RI = 0x40, MSR_DCD = 0x80,
};

template <size_t N> class ByteRing {
public:
    size_t size() const { return count_; }
    bool empty() const { return count_ == 0; }
    void clear() { head_ = count_ = 0; }
    void push(uint8_t b) { buf_[(head_ + count_++) % N] = b; }   // caller checks size()
    uint8_t pop() {
        uint8_t b = buf_[head_];
        head_ = (head_ + 1) % N;
        --count_;
        return b;
    }
private:
    std::array<uint8_t, N> buf_{};
    size_t head_ = 0, count_ = 0;
};

class Uart final : public Serial {
public:
    Uart(IrqLines& irq, CharSink& out) : irq_(irq), out_(out) {
        tx_.reserve(kTxHard);
        writer_ = std::thread([this] { write_loop(); });
    }
    ~Uart() override {   // delivers everything already sent by the guest
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        wake_.notify_one();
        writer_.join();
    }

    void attach(Bus& bus) override { bus.add_pio(layout::kCom1, 8, this); }

    // Registers are bytes; wider accesses touch consecutive ones.
    uint32_t pio_read(uint16_t port, unsigned size) override {
        std::lock_guard lock(mutex_);
        uint32_t v = 0;
        for (unsigned i = 0; i < size && i < 4; ++i)
            v |= uint32_t(read_reg(port - layout::kCom1 + i)) << (8 * i);
        return v;
    }
    void pio_write(uint16_t port, unsigned size, uint32_t value) override {
        std::lock_guard lock(mutex_);
        for (unsigned i = 0; i < size && i < 4; ++i)
            write_reg(port - layout::kCom1 + i, uint8_t(value >> (8 * i)));
    }

    void receive(const uint8_t* data, size_t len) override {
        std::lock_guard lock(mutex_);
        size_t take = std::min(len, kHostQueue - host_.size());
        for (size_t i = 0; i < take; ++i) host_.push(data[i]);
        refill();
        // The FIFO may have made a little room.
        for (; take < len && host_.size() < kHostQueue; ++take) host_.push(data[take]);
        if (take < len) overrun_ = true;
        update_irq();
    }

private:
    bool dlab() const { return lcr_ & LCR_DLAB; }
    bool loop() const { return mcr_ & MCR_LOOP; }
    bool thre() const { return tx_.size() < kTxSoft; }
    size_t depth() const { return fifo_on_ ? kFifo : 1; }

    uint8_t modem_lines() const {
        if (!loop()) return MSR_CTS | MSR_DSR | MSR_DCD;   // a ready peer
        return uint8_t((mcr_ & MCR_RTS ? MSR_CTS : 0) | (mcr_ & MCR_DTR ? MSR_DSR : 0) |
                       (mcr_ & MCR_OUT1 ? MSR_RI : 0) | (mcr_ & MCR_OUT2 ? MSR_DCD : 0));
    }

    // Highest-priority enabled cause, as an IIR value without the FIFO bits.
    uint8_t cause() const {
        if ((ier_ & IER_RLSI) && overrun_) return IIR_RLSI;
        // Data below the trigger level is reported as a timeout at once: host
        // input has no baud rate, so waiting four character times gains nothing.
        if ((ier_ & IER_RDI) && !rx_.empty() && !rx_hold_)
            return fifo_on_ && rx_.size() < trigger_ ? IIR_TIMEOUT : IIR_RDI;
        if ((ier_ & IER_THRI) && thr_pending_) return IIR_THRI;
        if ((ier_ & IER_MSI) && msr_delta_) return IIR_MSI;
        return IIR_NONE;
    }

    // On a PC, OUT2 enables the driver between INTR and the interrupt line. In
    // loopback the OUT2 pin is forced inactive, so the line is off there too.
    // IIR still shows the cause in both cases.
    void update_irq() {
        bool level = cause() != IIR_NONE && (mcr_ & MCR_OUT2) && !loop();
        if (level == line_) return;
        line_ = level;
        irq_.set_irq(layout::kGsiCom1, level);
    }

    // The line is edge-triggered. A UART drops the receive interrupt when RBR is
    // read or the FIFO cleared and raises it again for data still or newly there.
    // Our refill is instantaneous, so make that low phase explicit.
    void rx_changed() {
        rx_hold_ = true;
        update_irq();
        rx_hold_ = false;
        refill();
        update_irq();
    }

    void refill() {
        if (loop()) return;   // the receiver is disconnected from the line
        while (rx_.size() < depth() && !host_.empty()) rx_.push(host_.pop());
    }

    uint8_t read_reg(unsigned reg) {
        switch (reg) {
        case 0: {
            if (dlab()) return dll_;
            if (rx_.empty()) return rbr_;
            rbr_ = rx_.pop();
            rx_changed();
            return rbr_;
        }
        case 1: return dlab() ? dlm_ : ier_;
        case 2: {
            uint8_t c = cause();
            if (c == IIR_THRI) {   // reading clears THRE only when it is what is reported
                thr_pending_ = false;
                update_irq();
            }
            return c | (fifo_on_ ? IIR_FIFO : 0);
        }
        case 3: return lcr_;
        case 4: return mcr_;
        case 5: {
            uint8_t v = uint8_t((rx_.empty() ? 0 : LSR_DR) | (overrun_ ? LSR_OE : 0) |
                                (thre() ? LSR_THRE | LSR_TEMT : 0));
            overrun_ = false;
            update_irq();
            return v;
        }
        case 6: {
            uint8_t v = modem_lines() | msr_delta_;
            msr_delta_ = 0;
            update_irq();
            return v;
        }
        case 7: return scr_;
        }
        return 0xFF;
    }

    void write_reg(unsigned reg, uint8_t v) {
        switch (reg) {
        case 0:
            if (dlab()) dll_ = v;
            else transmit(v);
            break;
        case 1:
            if (dlab()) {
                dlm_ = v;
                break;
            }
            // Turning THRI on while the transmitter is empty interrupts at once.
            if ((v ^ ier_) & IER_THRI) thr_pending_ = (v & IER_THRI) && thre();
            ier_ = v & 0x0F;
            update_irq();
            break;
        case 2: {
            bool on = v & FCR_ENABLE;
            bool clear = on != fifo_on_ || (on && (v & FCR_CLEAR_RX));
            fifo_on_ = on;
            static constexpr uint8_t kTrigger[4] = {1, 4, 8, 14};
            trigger_ = on ? kTrigger[v >> 6] : 1;
            // Clearing the transmit FIFO is a no-op: those bytes are already sent.
            if (clear) {
                rx_.clear();
                rx_changed();
            }
            update_irq();
            break;
        }
        case 3: lcr_ = v; break;
        case 4: {
            uint8_t before = modem_lines();
            mcr_ = v & 0x1F;
            uint8_t now = modem_lines(), diff = before ^ now;
            if (diff & MSR_CTS) msr_delta_ |= MSR_DCTS;
            if (diff & MSR_DSR) msr_delta_ |= MSR_DDSR;
            if (diff & MSR_DCD) msr_delta_ |= MSR_DDCD;
            if (diff & before & MSR_RI) msr_delta_ |= MSR_TERI;   // trailing edge only
            refill();   // leaving loopback reconnects the receiver
            update_irq();
            break;
        }
        case 7: scr_ = v; break;
        default: break;   // LSR and MSR are read-only
        }
    }

    void transmit(uint8_t b) {
        // THRE drops while the byte is in the holding register and returns when it
        // has moved on; that makes a fresh edge per write, as on hardware.
        thr_pending_ = false;
        update_irq();
        if (loop()) {
            if (rx_.size() >= depth()) {
                overrun_ = true;
                if (!fifo_on_) {   // a 16450 overwrites RBR; a full FIFO is kept
                    rx_.clear();
                    rx_.push(b);
                }
            } else {
                rx_.push(b);
            }
        } else if (tx_.size() < kTxHard) {
            tx_.push_back(b);
            if (writer_idle_) {
                writer_idle_ = false;
                wake_.notify_one();
            }
        }
        thr_pending_ = thre();   // otherwise set by the writer once it catches up
        update_irq();
    }

    void write_loop() {
        std::vector<uint8_t> batch;
        batch.reserve(kTxHard);
        std::unique_lock lock(mutex_);
        for (;;) {
            while (tx_.empty() && !quit_) {
                writer_idle_ = true;
                wake_.wait(lock);
            }
            writer_idle_ = false;
            if (tx_.empty()) return;
            bool was_full = !thre();
            batch.swap(tx_);
            if (was_full) {
                thr_pending_ = true;
                update_irq();
            }
            lock.unlock();
            try {
                out_.put(batch.data(), batch.size());
            } catch (...) {
                // A broken terminal must not take the VM down.
            }
            batch.clear();
            lock.lock();
        }
    }

    IrqLines& irq_;
    CharSink& out_;
    std::mutex mutex_;
    std::condition_variable wake_;
    ByteRing<kHostQueue> host_;
    ByteRing<kFifo> rx_;
    std::vector<uint8_t> tx_;
    uint8_t ier_ = 0, lcr_ = 0x03, mcr_ = 0, scr_ = 0, dll_ = 12, dlm_ = 0, rbr_ = 0;
    uint8_t msr_delta_ = 0;
    size_t trigger_ = 1;
    bool fifo_on_ = false, overrun_ = false, thr_pending_ = false;
    bool rx_hold_ = false, line_ = false;
    bool writer_idle_ = false, quit_ = false;
    std::thread writer_;
};

}  // namespace

std::unique_ptr<Serial> Serial::create(IrqLines& irq, CharSink& out) {
    return std::make_unique<Uart>(irq, out);
}

}  // namespace vw
