#include "vw/hypervisor.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <thread>
#include <vector>

#include "vw/layout.h"
#include "whp_api.h"

namespace vw {
namespace {

using whp::api;

constexpr uint64_t kPageSize = 4096;

std::string format(const char* fmt, ...) __attribute__((format(gnu_printf, 1, 2)));
std::string format(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return buf;
}

void check(HRESULT hr, const char* what) {
    if (FAILED(hr))
        throw std::runtime_error(
            format("%s failed (error 0x%08lX)", what, static_cast<unsigned long>(hr)));
}

// Owns the partition and its vCPUs; safe to destroy at any stage of construction.
struct Partition {
    WHV_PARTITION_HANDLE handle = nullptr;
    UINT32 vps = 0;   // created so far
    Partition() = default;
    Partition(const Partition&) = delete;
    Partition& operator=(const Partition&) = delete;
    ~Partition() {
        while (vps) api().WHvDeleteVirtualProcessor(handle, --vps);
        if (handle) api().WHvDeletePartition(handle);
    }
};

struct Emulator {
    WHV_EMULATOR_HANDLE handle = nullptr;
    Emulator() = default;
    Emulator(const Emulator&) = delete;
    Emulator& operator=(const Emulator&) = delete;
    ~Emulator() {
        if (handle) api().WHvEmulatorDestroyEmulator(handle);
    }
};

// CPUID leaves we adjust; every other leaf gets Windows' own answer directly.
constexpr UINT32 kCpuidExits[] = {
    1, 5, 0x80000001, 0x8000000A,
    // Hypervisor leaves, including those Hyper-V would define.
    0x40000000, 0x40000001, 0x40000002, 0x40000003, 0x40000004, 0x40000005, 0x40000006,
    0x40000007, 0x40000008, 0x40000009, 0x4000000A, 0x4000000B, 0x4000000C,
    0x40000080, 0x40000081, 0x40000082,
};

// Policy for MSRs Windows does not implement itself:
//  - The few below are model-specific registers that operating systems touch
//    from the family/model number alone. They read as zero (except HWCR) and ignore writes.
//  - Any other MSR raises #GP, as on real hardware. Kernels probe with fault
//    handling, so this truthfully says "absent" rather than inventing a value.
bool msr_is_benign(uint32_t msr) {
    switch (msr) {
    case 0x00000017:   // IA32_PLATFORM_ID
    case 0x0000002A:   // EBL_CR_POWERON
    case 0x00000034:   // SMI_COUNT
    case 0x00000079:   // IA32_BIOS_UPDT_TRIG
    case 0x0000008B:   // IA32_BIOS_SIGN_ID / microcode revision
    case 0x000000CE:   // PLATFORM_INFO
    case 0x00000140:   // MISC_FEATURES_ENABLES
    case 0x000001A0:   // IA32_MISC_ENABLE
    case 0xC0010010:   // AMD SYSCFG
    case 0xC0010015:   // AMD HWCR
    case 0xC001001F:   // AMD NB_CFG
    case 0xC0010055:   // AMD interrupt pending / C1E
    case 0xC0011022:   // AMD DC_CFG
    case 0xC0011023:   // AMD BU_CFG
    case 0xC0011029:   // AMD DE_CFG
    case 0xC001102A:   // AMD BU_CFG2
    case 0xC001102D:   // AMD LS_CFG2
        return true;
    default:
        return false;
    }
}

// What all vCPUs share.
struct Machine {
    // stop holds why the VM stops: a flag, and with kStopFlag the exit code below
    // it. One atomic word makes "first call wins" and "flag implies code" hold
    // without a lock. kFailFlag: a vCPU left its reason in failure.
    static constexpr uint64_t kStopFlag = 1ull << 32, kResetFlag = 1ull << 33, kFailFlag = 1ull << 34;
    std::atomic<uint64_t> stop{0};

    GuestMemory& mem;
    Bus& bus;
    EoiListener* eoi = nullptr;
    Partition partition;

    std::mutex failure_mutex;
    std::optional<RunResult> failure;   // the first one

    Machine(GuestMemory& m, Bus& b) : mem(m), bus(b) {}
    bool stopping() const { return stop.load() != 0; }
    void request(uint64_t why) {
        uint64_t expected = 0;
        stop.compare_exchange_strong(expected, why);   // the first reason wins
        // Order matters: flag first, then cancel. WHP remembers a cancel issued while
        // a vCPU is not running and applies it to the next run call. So if it has
        // already tested the flag but not yet entered the guest, entry returns at once.
        for (UINT32 i = 0; i < partition.vps; ++i)
            api().WHvCancelRunVirtualProcessor(partition.handle, i, 0);
    }
};

// One vCPU. After construction, everything runs on its own thread.
class Cpu {
public:
    Cpu(Machine& vm, UINT32 index);
    void set_entry(const CpuEntry& e);
    void run();   // until the machine stops

private:
    std::optional<RunResult> loop();   // a result only on failure
    RunResult fail(RunResult::Kind kind, const std::string& reason) {
        std::string where = vm_.partition.vps > 1 ? format(" (CPU %u)", unsigned(index_)) : "";
        return {kind, 1, reason + where + "\n" + dump_registers()};
    }

    // Each returns an empty string, or the reason why the VM cannot continue.
    std::string on_io(const WHV_RUN_VP_EXIT_CONTEXT& exit);
    std::string on_memory(const WHV_RUN_VP_EXIT_CONTEXT& exit);
    void on_cpuid(const WHV_RUN_VP_EXIT_CONTEXT& exit);
    void on_msr(const WHV_RUN_VP_EXIT_CONTEXT& exit);

    void set_registers(const WHV_REGISTER_NAME* names, const WHV_REGISTER_VALUE* values,
                       UINT32 count);
    void end_instruction(const WHV_VP_EXIT_CONTEXT& vp, unsigned length);
    void clear_interrupt_shadow(const WHV_VP_EXIT_CONTEXT& vp);
    void raise_gp();
    void access_physical(uint64_t gpa, uint8_t* data, unsigned size, bool write);
    std::string dump_registers();

    static HRESULT CALLBACK io_callback(void* ctx, WHV_EMULATOR_IO_ACCESS_INFO* io) noexcept;
    static HRESULT CALLBACK memory_callback(void* ctx,
                                            WHV_EMULATOR_MEMORY_ACCESS_INFO* access) noexcept;
    static HRESULT CALLBACK get_registers_callback(void* ctx, const WHV_REGISTER_NAME* names,
                                                   UINT32 count,
                                                   WHV_REGISTER_VALUE* values) noexcept;
    static HRESULT CALLBACK set_registers_callback(void* ctx, const WHV_REGISTER_NAME* names,
                                                   UINT32 count,
                                                   const WHV_REGISTER_VALUE* values) noexcept;
    static HRESULT CALLBACK translate_callback(void* ctx, WHV_GUEST_VIRTUAL_ADDRESS gva,
                                               WHV_TRANSLATE_GVA_FLAGS flags,
                                               WHV_TRANSLATE_GVA_RESULT_CODE* result,
                                               WHV_GUEST_PHYSICAL_ADDRESS* gpa) noexcept;

    Machine& vm_;
    const UINT32 index_;
    Emulator emulator_;
};

class HypervisorImpl final : public Hypervisor {
public:
    HypervisorImpl(GuestMemory& mem, Bus& bus, unsigned cpus) : vm_(mem, bus) {
        create_partition(cpus);
        for (unsigned i = 0; i < cpus; ++i) cpus_.emplace_back(vm_, i);
    }

    void set_eoi_listener(EoiListener* l) override { vm_.eoi = l; }
    void set_entry(const CpuEntry& e) override { cpus_.front().set_entry(e); }
    RunResult run() override;
    void send(const ApicMessage& msg) override;
    void request_stop(int exit_code) override {
        vm_.request(Machine::kStopFlag | static_cast<uint32_t>(exit_code));
    }
    void request_reset() override { vm_.request(Machine::kResetFlag); }

private:
    void create_partition(unsigned cpus);
    template <class T>
    void set_property(WHV_PARTITION_PROPERTY_CODE code, const T& value, const char* what) {
        check(api().WHvSetPartitionProperty(vm_.partition.handle, code, &value, sizeof value), what);
    }

    Machine vm_;
    std::deque<Cpu> cpus_;   // never moved: Windows holds pointers to them
};

void HypervisorImpl::create_partition(unsigned cpus) {
    const whp::Api& w = api();
    WHV_CAPABILITY cap{};
    UINT32 written = 0;
    HRESULT hr = w.WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &cap, sizeof cap, &written);
    if (FAILED(hr) || !cap.HypervisorPresent)
        throw std::runtime_error(std::string("Windows Hypervisor Platform is not available. ") +
                                 whp::kEnableHint);

    cap = {};
    check(w.WHvGetCapability(WHvCapabilityCodeFeatures, &cap, sizeof cap, &written),
          "Reading hypervisor features");
    if (!cap.Features.LocalApicEmulation)
        throw std::runtime_error("This version of Windows cannot emulate a local APIC; "
                                 "please update Windows");

    cap = {};
    check(w.WHvGetCapability(WHvCapabilityCodeExtendedVmExits, &cap, sizeof cap, &written),
          "Reading hypervisor exit capabilities");
    if (!cap.ExtendedVmExits.X64CpuidExit || !cap.ExtendedVmExits.X64MsrExit)
        throw std::runtime_error("This version of Windows cannot intercept CPUID and MSR "
                                 "instructions; please update Windows");

    check(w.WHvCreatePartition(&vm_.partition.handle), "Creating the virtual machine");
    set_property(WHvPartitionPropertyCodeProcessorCount, UINT32{cpus}, "Setting the CPU count");
    set_property(WHvPartitionPropertyCodeLocalApicEmulationMode,
                 WHvX64LocalApicEmulationModeXApic, "Enabling the local APIC");

    WHV_EXTENDED_VM_EXITS exits{};
    exits.X64CpuidExit = 1;
    exits.X64MsrExit = 1;
    set_property(WHvPartitionPropertyCodeExtendedVmExits, exits, "Enabling CPUID and MSR exits");
    WHV_X64_MSR_EXIT_BITMAP msrs{};
    msrs.UnhandledMsrs = 1;   // only those Windows does not implement
    set_property(WHvPartitionPropertyCodeX64MsrExitBitmap, msrs, "Selecting MSR exits");
    set_property(WHvPartitionPropertyCodeCpuidExitList, kCpuidExits, "Selecting CPUID exits");

    check(w.WHvSetupPartition(vm_.partition.handle), "Setting up the virtual machine");
    check(w.WHvMapGpaRange(vm_.partition.handle, vm_.mem.data(), 0, vm_.mem.size(),
                           WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagWrite |
                               WHvMapGpaRangeFlagExecute),
          "Mapping guest memory");
    // The index is also the APIC ID. All but the first wait inside Windows until
    // the guest starts them with INIT and SIPI.
    while (vm_.partition.vps < cpus) {
        check(w.WHvCreateVirtualProcessor(vm_.partition.handle, vm_.partition.vps, 0),
              "Creating a virtual CPU");
        ++vm_.partition.vps;
    }
    if (cpus > 1) {
        // Each time-stamp counter began when its vCPU was created. Even a difference
        // of a few cycles makes Linux give them up for a clock that is far slower
        // to read. So start them all from zero while time stands still.
        check(w.WHvSuspendPartitionTime(vm_.partition.handle), "Pausing the virtual clock");
        const WHV_REGISTER_NAME name = WHvX64RegisterTsc;
        const WHV_REGISTER_VALUE zero{};
        for (UINT32 i = 0; i < cpus; ++i)
            check(w.WHvSetVirtualProcessorRegisters(vm_.partition.handle, i, &name, 1, &zero),
                  "Setting the virtual clock");
        check(w.WHvResumePartitionTime(vm_.partition.handle), "Resuming the virtual clock");
    }
}

Cpu::Cpu(Machine& vm, UINT32 index) : vm_(vm), index_(index) {
    WHV_EMULATOR_CALLBACKS cb{};
    cb.Size = sizeof cb;
    cb.WHvEmulatorIoPortCallback = io_callback;
    cb.WHvEmulatorMemoryCallback = memory_callback;
    cb.WHvEmulatorGetVirtualProcessorRegisters = get_registers_callback;
    cb.WHvEmulatorSetVirtualProcessorRegisters = set_registers_callback;
    cb.WHvEmulatorTranslateGvaPage = translate_callback;
    check(api().WHvEmulatorCreateEmulator(&cb, &emulator_.handle),
          "Creating the instruction emulator");
}

void Cpu::set_registers(const WHV_REGISTER_NAME* names,
                                   const WHV_REGISTER_VALUE* values, UINT32 count) {
    check(api().WHvSetVirtualProcessorRegisters(vm_.partition.handle, index_, names, count, values),
          "Setting CPU registers");
}

void Cpu::set_entry(const CpuEntry& e) {
    constexpr UINT32 kMax = 48;
    WHV_REGISTER_NAME names[kMax];
    WHV_REGISTER_VALUE values[kMax]{};
    UINT32 n = 0;
    auto next = [&](WHV_REGISTER_NAME name) -> WHV_REGISTER_VALUE& {
        names[n] = name;
        return values[n++];
    };
    auto segment = [&](WHV_REGISTER_NAME name, uint16_t selector, uint32_t limit,
                       uint16_t attributes) {
        auto& s = next(name).Segment;
        s.Selector = selector;
        s.Limit = limit;
        s.Attributes = attributes;
    };

    for (UINT32 r = WHvX64RegisterRax; r <= UINT32{WHvX64RegisterR15}; ++r)
        next(static_cast<WHV_REGISTER_NAME>(r)).Reg64 = r == WHvX64RegisterRbx   ? e.ebx
                                                        : r == WHvX64RegisterRsp ? e.esp
                                                        : r == WHvX64RegisterRsi ? e.esi
                                                                                 : 0;
    next(WHvX64RegisterRip).Reg64 = e.eip;
    next(WHvX64RegisterRflags).Reg64 = 2;   // bit 1 is always set; IF clear

    // Hidden segment state matching flat 4 GiB descriptors (G=1, D=1, accessed).
    segment(WHvX64RegisterCs, e.cs, 0xFFFFFFFF, 0xC09B);
    for (auto r : {WHvX64RegisterDs, WHvX64RegisterEs, WHvX64RegisterSs, WHvX64RegisterFs,
                   WHvX64RegisterGs})
        segment(r, e.ds, 0xFFFFFFFF, 0xC093);
    segment(WHvX64RegisterTr, 0, 0xFFFF, 0x008B);     // busy 32-bit TSS; the CPU insists on one
    segment(WHvX64RegisterLdtr, 0, 0xFFFF, 0x0082);

    auto& gdt = next(WHvX64RegisterGdtr).Table;
    gdt.Base = e.gdt_base;
    gdt.Limit = e.gdt_limit;
    next(WHvX64RegisterIdtr);   // empty: a fault before the guest installs an IDT is fatal

    next(WHvX64RegisterCr0).Reg64 = 0x11;   // PE | ET; paging off, caches on
    next(WHvX64RegisterCr2);
    next(WHvX64RegisterCr3);
    next(WHvX64RegisterCr4);
    next(WHvX64RegisterEfer);
    next(WHvX64RegisterDr6).Reg64 = 0xFFFF0FF0;
    next(WHvX64RegisterDr7).Reg64 = 0x400;
    // XCR0, PAT, MTRRs, FPU and APIC keep the reset values Windows gave them.
    set_registers(names, values, n);
}

void HypervisorImpl::send(const ApicMessage& msg) {
    WHV_INTERRUPT_CONTROL ic{};
    switch (msg.delivery_mode) {
    case 0: ic.Type = WHvX64InterruptTypeFixed; break;
    case 1: ic.Type = WHvX64InterruptTypeLowestPriority; break;
    case 4: ic.Type = WHvX64InterruptTypeNmi; break;
    default: return;   // SMI, INIT, ExtINT: not supported by this machine
    }
    if (msg.delivery_mode != 4 && msg.vector < 16) return;   // illegal vector
    ic.DestinationMode = msg.logical_dest ? WHvX64InterruptDestinationModeLogical
                                          : WHvX64InterruptDestinationModePhysical;
    ic.TriggerMode = msg.level && msg.delivery_mode != 4 ? WHvX64InterruptTriggerModeLevel
                                                         : WHvX64InterruptTriggerModeEdge;
    ic.Destination = msg.destination;
    ic.Vector = msg.vector;
    // Failure means the guest addressed an absent or disabled APIC. Real hardware
    // drops such messages too. WHP does its own locking and wakes a halted vCPU.
    api().WHvRequestInterrupt(vm_.partition.handle, &ic, sizeof ic);
}

std::optional<RunResult> Cpu::loop() try {
    for (;;) {
        if (vm_.stopping()) return {};

        WHV_RUN_VP_EXIT_CONTEXT exit{};
        HRESULT hr = api().WHvRunVirtualProcessor(vm_.partition.handle, index_, &exit, sizeof exit);
        if (FAILED(hr))
            return fail(RunResult::Kind::Error, format("Running the virtual CPU failed (0x%08lX)",
                                                       static_cast<unsigned long>(hr)));
        std::string error;
        switch (exit.ExitReason) {
        case WHvRunVpExitReasonX64IoPortAccess: error = on_io(exit); break;
        case WHvRunVpExitReasonMemoryAccess: error = on_memory(exit); break;
        case WHvRunVpExitReasonX64Cpuid: on_cpuid(exit); break;
        case WHvRunVpExitReasonX64MsrAccess: on_msr(exit); break;
        case WHvRunVpExitReasonX64ApicEoi:
            if (vm_.eoi) vm_.eoi->on_eoi(static_cast<uint8_t>(exit.ApicEoi.InterruptVector));
            break;
        case WHvRunVpExitReasonCanceled: break;   // the loop head decides
        case WHvRunVpExitReasonX64Halt:
            // Not expected: with APIC emulation, HLT waits inside Windows. If it
            // happens, resume after a pause. The guest sees a spurious wake-up,
            // which is harmless, and the host CPU does not spin.
            Sleep(1);
            break;
        case WHvRunVpExitReasonUnrecoverableException:
            return fail(RunResult::Kind::TripleFault, "The guest CPU triple-faulted");
        case WHvRunVpExitReasonInvalidVpRegisterValue:
            error = "The guest CPU state is invalid";
            break;
        case WHvRunVpExitReasonUnsupportedFeature:
            error = format("The guest used an unsupported CPU feature (code %d, parameter 0x%llX)",
                           static_cast<int>(exit.UnsupportedFeature.FeatureCode),
                           exit.UnsupportedFeature.FeatureParameter);
            break;
        default:
            error = format("Unexpected virtual CPU exit (reason 0x%X)",
                           static_cast<unsigned>(exit.ExitReason));
        }
        // A stop aborts emulation part-way, so it takes precedence over the error.
        if (!error.empty() && !vm_.stopping()) return fail(RunResult::Kind::Error, error);
    }
} catch (const std::exception& e) {
    return fail(RunResult::Kind::Error, std::string("Internal error: ") + e.what());
}

void Cpu::run() {
    std::optional<RunResult> failed = loop();
    if (!failed) return;
    {
        std::lock_guard lock(vm_.failure_mutex);
        if (!vm_.failure) vm_.failure = std::move(failed);
    }
    vm_.request(Machine::kFailFlag);   // ends the other vCPUs too
}

RunResult HypervisorImpl::run() {
    {
        // Joined on the way out, whatever happens.
        struct Threads {
            Machine& vm;
            std::vector<std::thread> list;
            ~Threads() {
                if (!vm.stopping()) vm.request(Machine::kResetFlag);   // only if starting one failed
                for (auto& t : list) t.join();
            }
        } threads{vm_, {}};
        for (size_t i = 1; i < cpus_.size(); ++i)
            threads.list.emplace_back([this, i] { cpus_[i].run(); });
        cpus_[0].run();
    }
    const uint64_t why = vm_.stop.load();
    if (why == Machine::kFailFlag) return *vm_.failure;
    if (why == Machine::kResetFlag) return {RunResult::Kind::Reset, 0, "reset"};
    return {RunResult::Kind::Stopped, static_cast<int>(static_cast<uint32_t>(why)), "stopped"};
}

// Moves past an instruction we completed on the guest's behalf.
void Cpu::end_instruction(const WHV_VP_EXIT_CONTEXT& vp, unsigned length) {
    uint64_t rip = vp.Rip + length;
    if (!vp.Cs.Long) rip &= 0xFFFFFFFF;   // EIP wraps outside 64-bit code
    WHV_REGISTER_NAME name = WHvX64RegisterRip;
    WHV_REGISTER_VALUE value{};
    value.Reg64 = rip;
    set_registers(&name, &value, 1);
    clear_interrupt_shadow(vp);
}

// STI and MOV SS block interrupts for one instruction. If that instruction was
// emulated, the CPU never saw it finish, so end the shadow here.
void Cpu::clear_interrupt_shadow(const WHV_VP_EXIT_CONTEXT& vp) {
    if (!vp.ExecutionState.InterruptShadow) return;
    WHV_REGISTER_NAME name = WHvRegisterInterruptState;
    WHV_REGISTER_VALUE value{};
    check(api().WHvGetVirtualProcessorRegisters(vm_.partition.handle, index_, &name, 1, &value),
          "Reading the interrupt state");
    value.InterruptState.InterruptShadow = 0;   // keep the NMI mask
    set_registers(&name, &value, 1);
}

void Cpu::raise_gp() {
    WHV_REGISTER_NAME name = WHvRegisterPendingInterruption;
    WHV_REGISTER_VALUE value{};
    auto& p = value.PendingInterruption;
    p.InterruptionPending = 1;
    p.InterruptionType = WHvX64PendingException;
    p.InterruptionVector = WHvX64ExceptionTypeGeneralProtectionFault;
    p.DeliverErrorCode = 1;
    p.ErrorCode = 0;
    set_registers(&name, &value, 1);   // RIP stays on the faulting instruction
}

std::string emulator_error(const char* what, HRESULT hr, WHV_EMULATOR_STATUS status) {
    return format("%s could not be emulated (result 0x%08lX, status 0x%X)", what,
                  static_cast<unsigned long>(hr), status.AsUINT32);
}

std::string Cpu::on_io(const WHV_RUN_VP_EXIT_CONTEXT& exit) {
    const auto& io = exit.IoPortAccess;
    const unsigned size = io.AccessInfo.AccessSize;
    const unsigned length = exit.VpContext.InstructionLength;

    if (io.AccessInfo.StringOp || length == 0 || (size != 1 && size != 2 && size != 4)) {
        WHV_EMULATOR_STATUS status{};
        HRESULT hr = api().WHvEmulatorTryIoEmulation(emulator_.handle, this, &exit.VpContext, &io,
                                                     &status);
        if (FAILED(hr) || !status.EmulationSuccessful)
            return emulator_error("A port I/O instruction", hr, status);
        clear_interrupt_shadow(exit.VpContext);
        return {};
    }

    // Plain IN and OUT are by far the most common, and need no emulator.
    if (io.AccessInfo.IsWrite) {
        const uint32_t mask = size == 4 ? ~0u : (1u << (size * 8)) - 1;
        vm_.bus.pio_write(io.PortNumber, size, static_cast<uint32_t>(io.Rax) & mask);
    } else {
        const uint32_t v = vm_.bus.pio_read(io.PortNumber, size);
        WHV_REGISTER_NAME name = WHvX64RegisterRax;
        WHV_REGISTER_VALUE value{};
        // Writing EAX clears the upper half of RAX; AL and AX leave the rest alone.
        const uint64_t mask = size == 4 ? ~0ull : (1ull << (size * 8)) - 1;
        value.Reg64 = (io.Rax & ~mask) | (v & mask);
        set_registers(&name, &value, 1);
    }
    end_instruction(exit.VpContext, length);
    return {};
}

std::string Cpu::on_memory(const WHV_RUN_VP_EXIT_CONTEXT& exit) {
    const auto& m = exit.MemoryAccess;
    if (m.AccessInfo.AccessType == WHvMemoryAccessExecute)
        return format("The guest jumped to 0x%llX, which is not RAM", m.Gpa);
    WHV_EMULATOR_STATUS status{};
    HRESULT hr =
        api().WHvEmulatorTryMmioEmulation(emulator_.handle, this, &exit.VpContext, &m, &status);
    if (FAILED(hr) || !status.EmulationSuccessful)
        return emulator_error(
            format("An instruction accessing device memory at 0x%llX", m.Gpa).c_str(), hr, status);
    clear_interrupt_shadow(exit.VpContext);
    return {};
}

void Cpu::on_cpuid(const WHV_RUN_VP_EXIT_CONTEXT& exit) {
    const auto& c = exit.CpuidAccess;
    const uint32_t leaf = static_cast<uint32_t>(c.Rax);
    uint32_t eax = static_cast<uint32_t>(c.DefaultResultRax);
    uint32_t ebx = static_cast<uint32_t>(c.DefaultResultRbx);
    uint32_t ecx = static_cast<uint32_t>(c.DefaultResultRcx);
    uint32_t edx = static_cast<uint32_t>(c.DefaultResultRdx);

    if (leaf >= 0x40000000 && leaf <= 0x400000FF) {
        eax = ebx = ecx = edx = 0;
        if (leaf == 0x40000000) {
            // Our own name and nothing more. Claiming to be Hyper-V would make
            // Linux use hypercalls and timers this partition does not offer.
            char name[12];
            std::memcpy(name, "VirtualWill", 12);   // 11 letters and a NUL
            eax = 0x40000000;                       // highest hypervisor leaf
            std::memcpy(&ebx, name, 4);
            std::memcpy(&ecx, name + 4, 4);
            std::memcpy(&edx, name + 8, 4);
        }
    } else if (leaf == 1) {
        ecx &= ~((1u << 3) |    // MONITOR/MWAIT: HLT is the only idle method
                 (1u << 5) |    // VMX: no nested virtualization
                 (1u << 21));   // x2APIC: the emulated APIC is xAPIC only
        ecx |= 1u << 31;        // running under a hypervisor
    } else if (leaf == 0x80000001) {
        ecx &= ~((1u << 2) |    // SVM
                 (1u << 29));   // MONITORX/MWAITX
    } else {
        eax = ebx = ecx = edx = 0;   // 5: MWAIT details; 0x8000000A: SVM details
    }

    const WHV_REGISTER_NAME names[] = {WHvX64RegisterRax, WHvX64RegisterRbx, WHvX64RegisterRcx,
                                       WHvX64RegisterRdx};
    WHV_REGISTER_VALUE values[4]{};
    values[0].Reg64 = eax;
    values[1].Reg64 = ebx;
    values[2].Reg64 = ecx;
    values[3].Reg64 = edx;
    set_registers(names, values, 4);
    const unsigned length = exit.VpContext.InstructionLength;
    end_instruction(exit.VpContext, length ? length : 2);
}

void Cpu::on_msr(const WHV_RUN_VP_EXIT_CONTEXT& exit) {
    const auto& m = exit.MsrAccess;
    if (!msr_is_benign(m.MsrNumber)) return raise_gp();
    if (!m.AccessInfo.IsWrite) {
        const WHV_REGISTER_NAME names[] = {WHvX64RegisterRax, WHvX64RegisterRdx};
        WHV_REGISTER_VALUE values[2]{};
        // HWCR.TscFreqSel: the TSC runs at the P0 frequency, as on every Zen
        // CPU. Linux reports a firmware bug if this bit is clear.
        if (m.MsrNumber == 0xC0010015) values[0].Reg64 = 1u << 24;
        set_registers(names, values, 2);
    }
    const unsigned length = exit.VpContext.InstructionLength;
    end_instruction(exit.VpContext, length ? length : 2);
}

// One guest-physical access, any size from 1 to 8 bytes. It is split at page
// boundaries, because RAM starts and ends on one and devices occupy whole pages.
void Cpu::access_physical(uint64_t gpa, uint8_t* data, unsigned size, bool write) {
    while (size) {
        unsigned n = static_cast<unsigned>(std::min<uint64_t>(size, kPageSize - gpa % kPageSize));
        if (uint8_t* ram = vm_.mem.translate(gpa, n)) {
            if (write) std::memcpy(ram, data, n);
            else std::memcpy(data, ram, n);
        } else {
            n = std::bit_floor(n);   // the bus takes 1, 2, 4 or 8 bytes
            uint64_t v = 0;
            if (write) {
                std::memcpy(&v, data, n);
                vm_.bus.mmio_write(gpa, n, v);
            } else {
                v = vm_.bus.mmio_read(gpa, n);
                std::memcpy(data, &v, n);
            }
        }
        gpa += n;
        data += n;
        size -= n;
    }
}

// Emulator callbacks. They run on their vCPU's thread, inside a Windows DLL, so no
// exception may escape. They fail once a stop is requested: REP instructions can
// repeat billions of times, and this is the only way to interrupt one.

HRESULT CALLBACK Cpu::io_callback(void* ctx, WHV_EMULATOR_IO_ACCESS_INFO* io) noexcept
try {
    auto& self = *static_cast<Cpu*>(ctx);
    if (self.vm_.stopping()) return E_ABORT;
    const unsigned size = io->AccessSize;
    if (size != 1 && size != 2 && size != 4) return E_INVALIDARG;
    if (io->Direction) self.vm_.bus.pio_write(io->Port, size, io->Data);
    else io->Data = self.vm_.bus.pio_read(io->Port, size);
    return S_OK;
} catch (...) {
    return E_FAIL;
}

HRESULT CALLBACK Cpu::memory_callback(
    void* ctx, WHV_EMULATOR_MEMORY_ACCESS_INFO* access) noexcept try {
    auto& self = *static_cast<Cpu*>(ctx);
    if (self.vm_.stopping()) return E_ABORT;
    if (access->AccessSize > sizeof access->Data) return E_INVALIDARG;
    self.access_physical(access->GpaAddress, access->Data, access->AccessSize,
                         access->Direction != 0);
    return S_OK;
} catch (...) {
    return E_FAIL;
}

HRESULT CALLBACK Cpu::get_registers_callback(void* ctx, const WHV_REGISTER_NAME* names,
                                                        UINT32 count,
                                                        WHV_REGISTER_VALUE* values) noexcept {
    auto& self = *static_cast<Cpu*>(ctx);
    return api().WHvGetVirtualProcessorRegisters(self.vm_.partition.handle, self.index_, names, count, values);
}

HRESULT CALLBACK Cpu::set_registers_callback(void* ctx, const WHV_REGISTER_NAME* names,
                                                        UINT32 count,
                                                        const WHV_REGISTER_VALUE* values) noexcept {
    auto& self = *static_cast<Cpu*>(ctx);
    return api().WHvSetVirtualProcessorRegisters(self.vm_.partition.handle, self.index_, names, count, values);
}

HRESULT CALLBACK Cpu::translate_callback(void* ctx, WHV_GUEST_VIRTUAL_ADDRESS gva,
                                                    WHV_TRANSLATE_GVA_FLAGS flags,
                                                    WHV_TRANSLATE_GVA_RESULT_CODE* result,
                                                    WHV_GUEST_PHYSICAL_ADDRESS* gpa) noexcept {
    auto& self = *static_cast<Cpu*>(ctx);
    WHV_TRANSLATE_GVA_RESULT r{};
    HRESULT hr = api().WHvTranslateGva(self.vm_.partition.handle, self.index_, gva, flags, &r, gpa);
    if (SUCCEEDED(hr)) *result = r.ResultCode;
    return hr;
}

std::string Cpu::dump_registers() {
    constexpr WHV_REGISTER_NAME names[] = {
        WHvX64RegisterRax, WHvX64RegisterRbx, WHvX64RegisterRcx, WHvX64RegisterRdx,
        WHvX64RegisterRsi, WHvX64RegisterRdi, WHvX64RegisterRbp, WHvX64RegisterRsp,
        WHvX64RegisterR8,  WHvX64RegisterR9,  WHvX64RegisterR10, WHvX64RegisterR11,
        WHvX64RegisterR12, WHvX64RegisterR13, WHvX64RegisterR14, WHvX64RegisterR15,
        WHvX64RegisterRip, WHvX64RegisterRflags, WHvX64RegisterCr0, WHvX64RegisterCr2,
        WHvX64RegisterCr3, WHvX64RegisterCr4, WHvX64RegisterEfer, WHvX64RegisterCs,
        WHvX64RegisterSs, WHvX64RegisterGdtr, WHvX64RegisterIdtr};
    constexpr const char* labels[] = {"RAX", "RBX", "RCX", "RDX", "RSI", "RDI", "RBP", "RSP",
                                      "R8 ", "R9 ", "R10", "R11", "R12", "R13", "R14", "R15",
                                      "RIP", "FLG", "CR0", "CR2", "CR3", "CR4", "EFR"};
    constexpr UINT32 count = std::size(names);
    WHV_REGISTER_VALUE v[count]{};
    if (FAILED(api().WHvGetVirtualProcessorRegisters(vm_.partition.handle, index_, names, count, v)))
        return "(CPU registers unavailable)";

    std::string out;
    for (size_t i = 0; i < std::size(labels); ++i)
        out += format("%s=%016llX%s", labels[i], v[i].Reg64, i % 4 == 3 ? "\n" : "  ");
    const auto& cs = v[23].Segment;
    const auto& ss = v[24].Segment;
    out += format("\nCS=%04X base %llX attr %04X  SS=%04X base %llX attr %04X\n", cs.Selector,
                  cs.Base, cs.Attributes, ss.Selector, ss.Base, ss.Attributes);
    out += format("GDT=%llX/%04X  IDT=%llX/%04X\nCode at RIP:", v[25].Table.Base, v[25].Table.Limit,
                  v[26].Table.Base, v[26].Table.Limit);

    // The bytes may cross into an unmapped page, so translate them one by one.
    const uint64_t code = v[16].Reg64 + cs.Base;
    for (unsigned i = 0; i < 16; ++i) {
        WHV_TRANSLATE_GVA_RESULT r{};
        WHV_GUEST_PHYSICAL_ADDRESS gpa = 0;
        uint8_t byte = 0;
        if (FAILED(api().WHvTranslateGva(vm_.partition.handle, index_, code + i,
                                         WHvTranslateGvaFlagValidateRead |
                                             WHvTranslateGvaFlagPrivilegeExempt,
                                         &r, &gpa)) ||
            r.ResultCode != WHvTranslateGvaResultSuccess || !vm_.mem.load(gpa, byte)) {
            out += " ??";
            break;
        }
        out += format(" %02X", byte);
    }
    return out;
}

}  // namespace

std::unique_ptr<Hypervisor> Hypervisor::create(GuestMemory& mem, Bus& bus, unsigned cpus) {
    if (cpus < 1 || cpus > layout::kMaxCpus) throw std::runtime_error("invalid number of CPUs");
    return std::make_unique<HypervisorImpl>(mem, bus, cpus);
}

}  // namespace vw
