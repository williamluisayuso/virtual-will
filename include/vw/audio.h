#pragma once
// Plays the guest's sound on this PC. Component: src/audio.
#include <memory>
#include "vw/interfaces.h"

namespace vw {

// Uses the speakers or headphones that Windows currently plays through, and only
// while there is something to play. Without any, it just takes the time.
class Speaker : public SoundOut {
public:
    static std::unique_ptr<Speaker> create();
    virtual void start(SoundSource& source) = 0;
    virtual void stop() = 0;   // idempotent; the source is not used after it returns
};

}  // namespace vw
