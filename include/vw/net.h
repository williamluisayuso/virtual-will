#pragma once
// Internet access for the guest without drivers or administrator rights: guest
// connections are re-made by this process with ordinary sockets (libslirp).
// Component: src/net.
//
// The guest sees 10.0.2.0/24: itself at 10.0.2.15 (from DHCP), the gateway at
// 10.0.2.2 and a name server at 10.0.2.3. src/net/firewall.h decides what it may
// reach: the internet, but not this PC or its local network. The other way round,
// only forwarded ports are open, and only to programs on this PC.
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>
#include "vw/interfaces.h"

namespace vw {

class UserNet : public FrameSink {
public:
    // Throws std::runtime_error if Windows networking is unavailable.
    static std::unique_ptr<UserNet> create();
    // deliver receives frames for the guest, on the network thread.
    // Returns the forwards that could not be opened, usually because another
    // program uses the port; everything else works without them.
    virtual std::vector<PortForward> start(std::function<void(const uint8_t*, size_t)> deliver,
                                           const std::vector<PortForward>& forwards = {}) = 0;
    virtual void stop() = 0;   // idempotent; joins; no deliver calls after it returns
};

}  // namespace vw
