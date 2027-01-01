// Plays sound through Windows' waveOut, which follows the default output by itself
// when, for example, headphones are plugged in.
//
// A thread of its own asks the source for one chunk whenever Windows has finished
// one. That makes the real sound hardware the clock of the virtual one.
#include "vw/audio.h"

#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace vw {
namespace {

using Clock = std::chrono::steady_clock;

constexpr size_t kFrames = kSoundRate / 100;      // 10 ms
constexpr size_t kChunks = 6;                     // so 60 ms between Linux and the speakers
constexpr unsigned kIdleChunks = 300;             // silence before the device is closed, as opening
                                                  // it again can take half a second
constexpr unsigned kRetryChunks = 200;            // how often to look for a device again
constexpr unsigned kStuckChunks = 100;            // without progress, before it is opened anew
// How long a sound waits for the device; wireless headphones can be slow. Must be less
// than what src/vm/main.cpp tells Linux.
constexpr std::chrono::milliseconds kPatience{4000};

class WaveSpeaker final : public Speaker {
public:
    ~WaveSpeaker() override { stop(); }

    void start(SoundSource& source) override {
        stop();
        source_ = &source;
        quit_ = false;
        thread_ = std::thread([this] { run(); });
    }
    void stop() override {
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        wake_.notify_all();
        if (thread_.joinable()) thread_.join();
        source_ = nullptr;
        awake_ = false;
    }
    void wake() override {
        {
            std::lock_guard lock(mutex_);
            awake_ = true;
        }
        wake_.notify_all();
    }

private:
    struct Chunk {
        WAVEHDR header;
        int16_t samples[kFrames * kSoundChannels];
    };

    bool quit() {
        std::lock_guard lock(mutex_);
        return quit_;
    }

    void run() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        done_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        while (done_) {
            {
                std::unique_lock lock(mutex_);
                wake_.wait(lock, [this] { return quit_ || awake_; });
                if (quit_) break;
                awake_ = false;
            }
            play();
            if (opener_.joinable()) adopt();   // waits for it
            close();
        }
        if (done_) CloseHandle(done_);
    }

    // Until the source has been silent for a while.
    void play() {
        stuck_ = 0;
        open();
        for (const auto start = Clock::now(); !quit() && !opened_ && Clock::now() - start < kPatience;) Sleep(5);
        auto next = Clock::now();
        unsigned without_device = 0;
        int16_t lost[kFrames * kSoundChannels];
        for (unsigned idle = 0; idle < kIdleChunks && !quit();) {
            if (opened_) adopt();
            const bool ready = device_ && wait_for_chunk(stuck_ ? 0 : 40);
            if (!ready) {   // keep the time without Windows, or Linux reports an error
                next += std::chrono::milliseconds(10);
                std::this_thread::sleep_until(next);
                if (device_ && ++stuck_ > kStuckChunks) close();
                if (!device_ && !opener_.joinable() && ++without_device % kRetryChunks == 0) open();
            } else {
                next = Clock::now();
                stuck_ = 0;
            }
            Chunk& chunk = chunks_[at_];
            const bool playing = source_->pull(ready ? chunk.samples : lost, kFrames, ready ? kFrames * (kChunks - 1) : 0);
            idle = playing ? 0 : idle + 1;
            if (!ready) continue;
            chunk.header.dwFlags &= ~DWORD(WHDR_DONE);
            if (waveOutWrite(device_, &chunk.header, sizeof chunk.header) != MMSYSERR_NOERROR) close();
            else at_ = (at_ + 1) % kChunks;
        }
    }

    bool wait_for_chunk(DWORD ms) {
        // Windows sets the flag from another thread.
        const volatile DWORD& flags = chunks_[at_].header.dwFlags;
        for (const ULONGLONG end = GetTickCount64() + ms; !(flags & WHDR_DONE);) {
            const ULONGLONG now = GetTickCount64();
            if (now >= end) return false;
            WaitForSingleObject(done_, DWORD(end - now));
        }
        MemoryBarrier();
        return true;
    }

    // Opening can take half a second or more, so it happens on the side.
    void open() {
        opener_ = std::thread([this] {
            WAVEFORMATEX format{};
            format.wFormatTag = WAVE_FORMAT_PCM;
            format.nChannels = kSoundChannels;
            format.nSamplesPerSec = kSoundRate;
            format.wBitsPerSample = 16;
            format.nBlockAlign = WORD(kSoundChannels * 2);
            format.nAvgBytesPerSec = kSoundRate * format.nBlockAlign;
            if (waveOutOpen(&device_opened_, WAVE_MAPPER, &format, DWORD_PTR(done_), 0, CALLBACK_EVENT) != MMSYSERR_NOERROR)
                device_opened_ = nullptr;
            opened_ = true;
        });
    }

    // Starts with silence, so that the source is never asked for more than real time.
    void adopt() {
        opener_.join();
        opened_ = false;
        device_ = device_opened_;
        if (!device_) return;
        at_ = 0;
        stuck_ = 0;
        for (Chunk& c : chunks_) {
            c = {};
            c.header.lpData = reinterpret_cast<LPSTR>(c.samples);
            c.header.dwBufferLength = sizeof c.samples;
            if (waveOutPrepareHeader(device_, &c.header, sizeof c.header) != MMSYSERR_NOERROR ||
                waveOutWrite(device_, &c.header, sizeof c.header) != MMSYSERR_NOERROR)
                return close();
        }
    }

    void close() {
        if (!device_) return;
        waveOutReset(device_);
        for (Chunk& c : chunks_)
            if (c.header.dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(device_, &c.header, sizeof c.header);
        waveOutClose(device_);
        device_ = nullptr;
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    bool quit_ = true, awake_ = false;
    std::thread thread_;
    SoundSource* source_ = nullptr;
    // Only the thread uses these.
    HANDLE done_ = nullptr;
    HWAVEOUT device_ = nullptr;
    std::array<Chunk, kChunks> chunks_{};
    size_t at_ = 0;
    unsigned stuck_ = 0;
    // Opens the device. Owns device_opened_ until opened_ is set.
    std::thread opener_;
    HWAVEOUT device_opened_ = nullptr;
    std::atomic<bool> opened_{false};
};

}  // namespace

std::unique_ptr<Speaker> Speaker::create() { return std::make_unique<WaveSpeaker>(); }

}  // namespace vw
