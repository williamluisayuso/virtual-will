#pragma once
// The window that shows the guest's screen. Component: src/ui.
#include <functional>
#include <memory>
#include "vw/interfaces.h"

namespace vw {

class Window : public Screen {
public:
    struct Handlers {   // called on the window's thread
        std::function<void(const InputEvent*, size_t)> keyboard, tablet;
        std::function<void()> quit;   // the user insists on closing the window
    };
    // Opens the window. Throws std::runtime_error if that is impossible.
    static std::unique_ptr<Window> create(bool visible = true);
    // Where input goes. Closing the window presses the guest's power key first.
    virtual void connect(Handlers handlers) = 0;
    virtual void disconnect() = 0;   // idempotent; no handler runs after it returns
};

}  // namespace vw
