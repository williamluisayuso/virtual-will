// Unit tests for src/audio. They play silence, so nobody hears them. They also pass on
// a PC without speakers.
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include "check.h"
#include "vw/audio.h"

using namespace vw;
using Clock = std::chrono::steady_clock;

namespace {

struct Source : SoundSource {
    std::atomic<bool> playing{false};
    std::atomic<size_t> frames{0}, calls{0}, most_queued{0};
    bool pull(int16_t* out, size_t n, size_t queued) override {
        std::memset(out, 0, n * 4);
        frames += n;
        ++calls;
        if (queued > most_queued) most_queued = queued;
        return playing;
    }
};

void wait(double seconds) { std::this_thread::sleep_for(std::chrono::duration<double>(seconds)); }

}  // namespace

int main() {
    auto speaker = Speaker::create();
    speaker->stop();   // never started
    Source s;
    speaker->start(s);
    wait(0.2);
    CHECK(s.calls == 0);   // nothing to play, so the sound device stays closed

    s.playing = true;
    const auto woken = Clock::now();
    speaker->wake();
    while (!s.calls && Clock::now() - woken < std::chrono::seconds(5)) wait(0.005);   // opening takes a moment
    std::printf("  first sound after %.0f ms\n", std::chrono::duration<double, std::milli>(Clock::now() - woken).count());
    wait(0.3);
    const size_t before = s.frames;
    const auto t = Clock::now();
    CHECK(before > 0);
    wait(3);
    const double rate = double(s.frames - before) / std::chrono::duration<double>(Clock::now() - t).count();
    std::printf("  %.0f frames per second, %zu queued\n", rate, s.most_queued.load());
    CHECK(rate > 46500 && rate < 49500);
    CHECK(s.most_queued < kSoundRate / 10);

    s.playing = false;     // falls asleep after a moment of silence
    wait(4);
    const size_t quiet = s.calls;
    wait(0.3);
    CHECK(s.calls == quiet);
    s.playing = true;      // and wakes up again
    const auto again = Clock::now();
    speaker->wake();
    while (s.calls == quiet && Clock::now() - again < std::chrono::seconds(5)) wait(0.005);
    std::printf("  and after a pause %.0f ms\n", std::chrono::duration<double, std::milli>(Clock::now() - again).count());
    CHECK(s.calls > quiet);

    const auto stop = Clock::now();
    speaker->stop();
    CHECK(Clock::now() - stop < std::chrono::seconds(1));
    const size_t stopped = s.calls;
    speaker->wake();
    wait(0.2);
    CHECK(s.calls == stopped);
    speaker->stop();

    for (int i = 0; i < 20; ++i) {   // starting and stopping at any moment
        speaker->start(s);
        speaker->wake();
        wait(0.005 * i);
        speaker->stop();
    }
    speaker->start(s);
    speaker->wake();
    speaker.reset();
    return check_summary("test_audio");
}
