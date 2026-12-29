#include "legacy_devices.h"
#include "vw/platform.h"

namespace vw {
namespace {

class LegacyPlatformImpl final : public LegacyPlatform {
public:
    LegacyPlatformImpl(IrqLines& irq, VmControl& ctl, uint64_t ram_size)
        : pit_(irq), rtc_(ram_size), pm1_(ctl), reset_(ctl) {}

    void attach(Bus& bus) override {
        pic_.attach(bus);
        pit_.attach(bus);
        rtc_.attach(bus);
        pm1_.attach(bus);
        pm_timer_.attach(bus);
        reset_.attach(bus);
    }
    void start() override { pit_.start(); }
    void stop() override { pit_.stop(); }

private:
    platform::Pic pic_;
    platform::Pit pit_;  // its destructor joins the timer thread
    platform::Rtc rtc_;
    platform::Pm1 pm1_;
    platform::PmTimer pm_timer_;
    platform::ResetPorts reset_;
};

}  // namespace

std::unique_ptr<LegacyPlatform> LegacyPlatform::create(IrqLines& irq, VmControl& ctl,
                                                       uint64_t ram_size) {
    return std::make_unique<LegacyPlatformImpl>(irq, ctl, ram_size);
}

}  // namespace vw
