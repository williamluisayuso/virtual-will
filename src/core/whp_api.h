#pragma once
// Run-time binding to the Windows Hypervisor Platform DLLs. They exist only
// while the Windows feature is on; importing them normally would make Windows
// refuse to start the program, before we could explain how to fix it.
#include <windows.h>
#include <winhvplatform.h>
#include <winhvemulation.h>

namespace vw::whp {

#define VW_WHP_PLATFORM_FUNCTIONS(X)   \
    X(WHvGetCapability)                \
    X(WHvCreatePartition)              \
    X(WHvSetPartitionProperty)         \
    X(WHvSetupPartition)               \
    X(WHvDeletePartition)              \
    X(WHvMapGpaRange)                  \
    X(WHvTranslateGva)                 \
    X(WHvCreateVirtualProcessor)       \
    X(WHvDeleteVirtualProcessor)       \
    X(WHvRunVirtualProcessor)          \
    X(WHvCancelRunVirtualProcessor)    \
    X(WHvGetVirtualProcessorRegisters) \
    X(WHvSetVirtualProcessorRegisters) \
    X(WHvRequestInterrupt)             \
    X(WHvSuspendPartitionTime)         \
    X(WHvResumePartitionTime)

#define VW_WHP_EMULATION_FUNCTIONS(X) \
    X(WHvEmulatorCreateEmulator)      \
    X(WHvEmulatorDestroyEmulator)     \
    X(WHvEmulatorTryIoEmulation)      \
    X(WHvEmulatorTryMmioEmulation)

struct Api {
#define VW_DECLARE(name) decltype(&::name) name = nullptr;
    VW_WHP_PLATFORM_FUNCTIONS(VW_DECLARE)
    VW_WHP_EMULATION_FUNCTIONS(VW_DECLARE)
#undef VW_DECLARE
};

// Loaded once, on first use. Throws std::runtime_error if unavailable.
const Api& api();

// The advice shown whenever the platform is missing or switched off.
extern const char* const kEnableHint;

}  // namespace vw::whp
