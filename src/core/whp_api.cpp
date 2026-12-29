#include "whp_api.h"

#include <stdexcept>
#include <string>

namespace vw::whp {

const char* const kEnableHint =
    "Open \"Turn Windows features on or off\", tick \"Windows Hypervisor Platform\", "
    "restart Windows and try again. Virtualization (Intel VT-x or AMD-V) must also be "
    "enabled in the BIOS/UEFI settings.";

namespace {

HMODULE load(const wchar_t* dll) {
    // System32 only, so a DLL planted next to the program is never picked up.
    HMODULE m = LoadLibraryExW(dll, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m)
        throw std::runtime_error(
            std::string("Windows Hypervisor Platform is not installed. ") + kEnableHint);
    return m;   // kept until the process exits
}

template <class Fn>
void bind(HMODULE m, const char* name, Fn& out) {
    out = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(m, name)));
    if (!out)
        throw std::runtime_error(std::string("Windows Hypervisor Platform lacks ") + name +
                                 "; this version of Windows is too old");
}

Api load_api() {
    Api a;
    HMODULE platform = load(L"WinHvPlatform.dll");
    HMODULE emulation = load(L"WinHvEmulation.dll");
#define VW_BIND(name) bind(platform, #name, a.name);
    VW_WHP_PLATFORM_FUNCTIONS(VW_BIND)
#undef VW_BIND
#define VW_BIND(name) bind(emulation, #name, a.name);
    VW_WHP_EMULATION_FUNCTIONS(VW_BIND)
#undef VW_BIND
    return a;
}

}  // namespace

const Api& api() {
    static const Api a = load_api();
    return a;
}

}  // namespace vw::whp
