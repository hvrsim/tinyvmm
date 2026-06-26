#include "platform/whpx/WhpxVcpu.h"

#include "core/GuestExit.h"
#include "core/IoBus.h"
#include "core/MmioBus.h"
#include "platform/whpx/WhpxHypervisor.h"

#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

namespace tinyvmm {

namespace {

    constexpr std::uint32_t MsrTestControl = 0x33;
    constexpr std::uint32_t MsrMiscFeaturesEnables = 0x140;
    constexpr std::uint32_t MsrIa32PerfStatus = 0x198;
    constexpr std::uint32_t MsrIa32PerfControl = 0x199;
    constexpr std::uint32_t MsrMiscPowerManagement = 0x1aa;
    constexpr std::uint32_t MsrTurboRatioLimit = 0x1ad;
    constexpr std::uint32_t MsrTurboRatioLimit1 = 0x1ae;
    constexpr std::uint32_t MsrTurboRatioLimit2 = 0x1af;

    [[noreturn]] void throwHresult(const char* what, HRESULT hr)
    {
        throw std::runtime_error(std::format("{} failed (hr={:#010x})", what, static_cast<std::uint32_t>(hr)));
    }

    bool traceEnabled()
    {
        static const bool enabled = std::getenv("TINYVMM_TRACE") != nullptr;
        return enabled;
    }

    template <typename... Args>
    void trace(std::format_string<Args...> format, Args&&... args)
    {
        std::cerr << std::format(format, std::forward<Args>(args)...);
    }

    constexpr std::uint64_t BootGdtStart = 0x500;
    constexpr std::uint64_t BootIdtStart = 0x520;
    constexpr std::size_t BootGdtBytes = 4 * sizeof(std::uint64_t);

    constexpr std::uint64_t RflagsReserved = 0x2; // Bit 1 is reserved and must be set.
    constexpr std::uint64_t RflagsInterruptEnable = 1ull << 9;

    bool isReadZeroMsr(std::uint32_t msr)
    {
        switch (msr) {
        case MsrTestControl:
        case MsrIa32PerfStatus:
        case MsrIa32PerfControl:
        case MsrMiscPowerManagement:
        case MsrTurboRatioLimit:
        case MsrTurboRatioLimit1:
        case MsrTurboRatioLimit2:
            return true;
        default:
            return false;
        }
    }

    bool isWritableShadowMsr(std::uint32_t msr)
    {
        return msr == MsrMiscFeaturesEnables;
    }

    WHV_X64_SEGMENT_REGISTER makeSegment(std::uint64_t base, std::uint32_t limit, std::uint16_t selector,
        std::uint16_t type, std::uint16_t nonSystem, std::uint16_t present, std::uint16_t is32Bit, std::uint16_t granularity)
    {
        WHV_X64_SEGMENT_REGISTER segment {};
        segment.Base = base;
        segment.Limit = limit;
        segment.Selector = selector;
        segment.SegmentType = type;
        segment.NonSystemSegment = nonSystem;
        segment.DescriptorPrivilegeLevel = 0;
        segment.Present = present;
        segment.Available = 0;
        segment.Long = 0;
        segment.Default = is32Bit;
        segment.Granularity = granularity;
        return segment;
    }

} // namespace

std::unique_ptr<Vcpu> WhpxVcpu::create(WhpxHypervisor& hypervisor, std::uint32_t vpIndex, IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config)
{
    WHV_EMULATOR_CALLBACKS callbacks {};
    callbacks.Size = sizeof(callbacks);
    callbacks.WHvEmulatorIoPortCallback = &WhpxVcpu::onIoPortAccess;
    callbacks.WHvEmulatorMemoryCallback = &WhpxVcpu::onMemoryAccess;
    callbacks.WHvEmulatorGetVirtualProcessorRegisters = &WhpxVcpu::onGetRegisters;
    callbacks.WHvEmulatorSetVirtualProcessorRegisters = &WhpxVcpu::onSetRegisters;
    callbacks.WHvEmulatorTranslateGvaPage = &WhpxVcpu::onTranslateGva;

    WHV_EMULATOR_HANDLE emulator = nullptr;
    HRESULT hr = WHvEmulatorCreateEmulator(&callbacks, &emulator);
    if (FAILED(hr))
        throwHresult("WHvEmulatorCreateEmulator", hr);

    std::unique_ptr<WhpxVcpu> vcpu(new WhpxVcpu(hypervisor, vpIndex, hypervisor.partition(), emulator, ioBus, mmioBus));

    switch (config.bootMode) {
    case CpuBootMode::FlatRealMode:
        vcpu->resetToRealMode();
        break;
    case CpuBootMode::ResetVector:
        // Keep WHPX's architectural reset state (CS:IP = 0xF000:0xFFF0, i.e.
        // linear 0xFFFFFFF0), which is where firmware expects to start.
        break;
    case CpuBootMode::Pvh32:
        vcpu->setupPvh(config.entryPoint, config.bootInfoAddress);
        break;
    }

    return vcpu;
}

WhpxVcpu::WhpxVcpu(WhpxHypervisor& hypervisor, std::uint32_t vpIndex, WHV_PARTITION_HANDLE partition, WHV_EMULATOR_HANDLE emulator, IoBus& ioBus, MmioBus& mmioBus)
    : m_hypervisor(hypervisor)
    , m_vpIndex(vpIndex)
    , m_partition(partition)
    , m_emulator(emulator)
    , m_ioBus(ioBus)
    , m_mmioBus(mmioBus)
{
}

WhpxVcpu::~WhpxVcpu()
{
    if (m_emulator)
        WHvEmulatorDestroyEmulator(m_emulator);
    if (m_partition)
        WHvDeleteVirtualProcessor(m_partition, m_vpIndex);
}

void WhpxVcpu::resetToRealMode()
{
    // Flat real mode starting at guest physical address 0.
    WHV_X64_SEGMENT_REGISTER code = makeSegment(0, 0xffff, 0, 0xb, 1, 1, 0, 0);
    WHV_X64_SEGMENT_REGISTER data = makeSegment(0, 0xffff, 0, 0x3, 1, 1, 0, 0);

    const WHV_REGISTER_NAME names[] = {
        WHvX64RegisterCs,
        WHvX64RegisterDs,
        WHvX64RegisterEs,
        WHvX64RegisterFs,
        WHvX64RegisterGs,
        WHvX64RegisterSs,
        WHvX64RegisterRip,
        WHvX64RegisterRflags,
    };
    WHV_REGISTER_VALUE values[8] {};
    values[0].Segment = code;
    values[1].Segment = data;
    values[2].Segment = data;
    values[3].Segment = data;
    values[4].Segment = data;
    values[5].Segment = data;
    values[6].Reg64 = 0;
    values[7].Reg64 = RflagsReserved;

    HRESULT hr = WHvSetVirtualProcessorRegisters(m_partition, m_vpIndex, names, 8, values);
    if (FAILED(hr))
        throwHresult("WHvSetVirtualProcessorRegisters(real mode)", hr);
}

// Configures flat 32-bit protected mode for a PVH entry point. The PVH boot
// protocol enters with paging disabled, flat 4GiB code/data segments, %ebx
// holding the physical address of the hvm_start_info structure, and %eip at the
// 32-bit entry point. Mirrors KvmVcpu::setupPvh / Cloud Hypervisor's PVH state.
void WhpxVcpu::setupPvh(std::uint64_t entryPoint, std::uint64_t bootInfoAddress)
{
    WHV_X64_SEGMENT_REGISTER code = makeSegment(0, 0xffffffff, 0x08, 0xb, 1, 1, 1, 1);
    WHV_X64_SEGMENT_REGISTER data = makeSegment(0, 0xffffffff, 0x10, 0x3, 1, 1, 1, 1);
    WHV_X64_SEGMENT_REGISTER task = makeSegment(0, 0x67, 0x18, 0xb, 0, 1, 1, 0);

    WHV_X64_TABLE_REGISTER gdt {};
    gdt.Base = BootGdtStart;
    gdt.Limit = static_cast<std::uint16_t>(BootGdtBytes - 1);

    WHV_X64_TABLE_REGISTER idt {};
    idt.Base = BootIdtStart;
    idt.Limit = sizeof(std::uint64_t) - 1;

    const WHV_REGISTER_NAME names[] = {
        WHvX64RegisterCs,
        WHvX64RegisterDs,
        WHvX64RegisterEs,
        WHvX64RegisterFs,
        WHvX64RegisterGs,
        WHvX64RegisterSs,
        WHvX64RegisterTr,
        WHvX64RegisterGdtr,
        WHvX64RegisterIdtr,
        WHvX64RegisterCr0,
        WHvX64RegisterCr4,
        WHvX64RegisterEfer,
        WHvX64RegisterRip,
        WHvX64RegisterRbx,
        WHvX64RegisterRflags,
    };
    WHV_REGISTER_VALUE values[15] {};
    values[0].Segment = code;
    values[1].Segment = data;
    values[2].Segment = data;
    values[3].Segment = data;
    values[4].Segment = data;
    values[5].Segment = data;
    values[6].Segment = task;
    values[7].Table = gdt;
    values[8].Table = idt;
    values[9].Reg64 = 0x1; // CR0.PE only.
    values[10].Reg64 = 0; // CR4.
    values[11].Reg64 = 0; // EFER: no long mode.
    values[12].Reg64 = entryPoint;
    values[13].Reg64 = bootInfoAddress; // PVH: %ebx -> hvm_start_info.
    values[14].Reg64 = RflagsReserved;

    HRESULT hr = WHvSetVirtualProcessorRegisters(m_partition, m_vpIndex, names, 15, values);
    if (FAILED(hr))
        throwHresult("WHvSetVirtualProcessorRegisters(PVH)", hr);
}

// Clears the WHPX "halt suspend" internal activity bit so that re-entering the
// guest after an idle HLT delivers the now-pending interrupt instead of halting
// again immediately.
void WhpxVcpu::kickOutOfHalt()
{
    const WHV_REGISTER_NAME name = WHvRegisterInternalActivityState;
    WHV_REGISTER_VALUE value {};
    if (FAILED(WHvGetVirtualProcessorRegisters(m_partition, m_vpIndex, &name, 1, &value)))
        return;
    if (!value.InternalActivity.HaltSuspend)
        return;
    value.InternalActivity.HaltSuspend = 0;
    WHvSetVirtualProcessorRegisters(m_partition, m_vpIndex, &name, 1, &value);
}

bool WhpxVcpu::consumeCallbackOutcome()
{
    if (m_callbackException) {
        std::exception_ptr error = std::exchange(m_callbackException, nullptr);
        m_guestExitRequested = false;
        std::rethrow_exception(error);
    }
    return std::exchange(m_guestExitRequested, false);
}

void WhpxVcpu::advanceInstruction(const WHV_VP_EXIT_CONTEXT& vp)
{
    const WHV_REGISTER_NAME name = WHvX64RegisterRip;
    WHV_REGISTER_VALUE value {};
    value.Reg64 = vp.Rip + vp.InstructionLength;
    HRESULT hr = WHvSetVirtualProcessorRegisters(m_partition, m_vpIndex, &name, 1, &value);
    if (FAILED(hr))
        throwHresult("WHvSetVirtualProcessorRegisters(rip)", hr);
}

void WhpxVcpu::completeIoRead(const WHV_VP_EXIT_CONTEXT& vp, std::uint64_t rax, std::uint8_t size, std::uint32_t value)
{
    // Merge the result into RAX with the width the instruction used: byte and
    // word reads preserve the upper register bits, while a 32-bit read clears
    // the upper 32 bits of RAX. Then advance past the instruction, batching both
    // register updates into a single call.
    std::uint64_t merged = rax;
    switch (size) {
    case 1:
        merged = (rax & ~0xffull) | (value & 0xff);
        break;
    case 2:
        merged = (rax & ~0xffffull) | (value & 0xffff);
        break;
    default:
        merged = value;
        break;
    }

    const WHV_REGISTER_NAME names[] = { WHvX64RegisterRax, WHvX64RegisterRip };
    WHV_REGISTER_VALUE values[2] {};
    values[0].Reg64 = merged;
    values[1].Reg64 = vp.Rip + vp.InstructionLength;
    HRESULT hr = WHvSetVirtualProcessorRegisters(m_partition, m_vpIndex, names, 2, values);
    if (FAILED(hr))
        throwHresult("WHvSetVirtualProcessorRegisters(rax)", hr);
}

void WhpxVcpu::completeMsrRead(const WHV_VP_EXIT_CONTEXT& vp, std::uint64_t value)
{
    const WHV_REGISTER_NAME names[] = { WHvX64RegisterRax, WHvX64RegisterRdx, WHvX64RegisterRip };
    WHV_REGISTER_VALUE values[3] {};
    values[0].Reg64 = static_cast<std::uint32_t>(value);
    values[1].Reg64 = static_cast<std::uint32_t>(value >> 32);
    values[2].Reg64 = vp.Rip + vp.InstructionLength;

    HRESULT hr = WHvSetVirtualProcessorRegisters(m_partition, m_vpIndex, names, 3, values);
    if (FAILED(hr))
        throwHresult("WHvSetVirtualProcessorRegisters(msr read)", hr);
}

void WhpxVcpu::handleMsrAccess(const WHV_RUN_VP_EXIT_CONTEXT& exit)
{
    const WHV_X64_MSR_ACCESS_CONTEXT& msr = exit.MsrAccess;
    if (!isReadZeroMsr(msr.MsrNumber) && !isWritableShadowMsr(msr.MsrNumber))
        throw std::runtime_error(std::format("unhandled WHPX MSR {} from {:#x} at rip {:#x}",
            msr.AccessInfo.IsWrite ? "write" : "read", msr.MsrNumber, exit.VpContext.Rip));

    if (msr.AccessInfo.IsWrite) {
        if (traceEnabled())
            trace("[trace] MSR write msr={:#x} value={:#x}:{:#x}\n", msr.MsrNumber, msr.Rdx, msr.Rax);
        if (msr.MsrNumber == MsrMiscFeaturesEnables)
            m_miscFeaturesEnables = (msr.Rdx << 32) | (msr.Rax & 0xffffffffull);
        advanceInstruction(exit.VpContext);
        return;
    }

    if (msr.MsrNumber == MsrMiscFeaturesEnables) {
        if (traceEnabled())
            trace("[trace] MSR read msr={:#x} value={:#x}\n", msr.MsrNumber, m_miscFeaturesEnables);
        completeMsrRead(exit.VpContext, m_miscFeaturesEnables);
        return;
    }

    if (traceEnabled())
        trace("[trace] MSR read msr={:#x} value=0\n", msr.MsrNumber);
    completeMsrRead(exit.VpContext, 0);
}

void WhpxVcpu::run()
{
    for (;;) {
        WHV_RUN_VP_EXIT_CONTEXT exit {};
        HRESULT hr = WHvRunVirtualProcessor(m_partition, m_vpIndex, &exit, sizeof(exit));
        if (FAILED(hr))
            throwHresult("WHvRunVirtualProcessor", hr);

        if (traceEnabled())
            trace("[trace] exit={} rip={:#x}\n", static_cast<int>(exit.ExitReason), exit.VpContext.Rip);

        switch (exit.ExitReason) {
        case WHvRunVpExitReasonX64IoPortAccess: {
            const WHV_X64_IO_PORT_ACCESS_CONTEXT& io = exit.IoPortAccess;

            // String I/O (INS/OUTS) is rare; defer it to the full instruction
            // emulator, which walks the repeat count and updates RSI/RDI/RCX.
            if (io.AccessInfo.StringOp) {
                WHV_EMULATOR_STATUS status {};
                hr = WHvEmulatorTryIoEmulation(m_emulator, this, &exit.VpContext, &io, &status);
                if (consumeCallbackOutcome())
                    return;
                if (FAILED(hr))
                    throwHresult("WHvEmulatorTryIoEmulation", hr);
                if (!status.EmulationSuccessful)
                    throw std::runtime_error(std::format("string I/O emulation failed (status={:#010x}) at rip {:#x}",
                        status.AsUINT32, exit.VpContext.Rip));
                break;
            }

            // Fast path: the exit context already carries the decoded access
            // (port, size, direction, and the RAX value), so dispatch straight
            // to the bus without re-decoding the instruction — mirroring KVM's
            // KVM_EXIT_IO and QEMU's whpx_handle_portio. Routing every access
            // through the heavyweight instruction emulator would make trapped
            // port reads far too slow for the guest's PIT-based TSC calibration
            // loop (inb(0x42)) to converge.
            const auto size = static_cast<std::uint8_t>(io.AccessInfo.AccessSize);
            try {
                if (io.AccessInfo.IsWrite) {
                    const auto value = static_cast<std::uint32_t>(io.Rax);
                    if (traceEnabled())
                        trace("[trace] IO out port={:#x} size={} value={:#x}\n", io.PortNumber, size, value);
                    m_ioBus.write(io.PortNumber, size, value);
                    advanceInstruction(exit.VpContext);
                } else {
                    const std::uint32_t value = m_ioBus.read(io.PortNumber, size);
                    if (traceEnabled())
                        trace("[trace] IO in port={:#x} size={} value={:#x}\n", io.PortNumber, size, value);
                    completeIoRead(exit.VpContext, io.Rax, size, value);
                }
            } catch (const GuestExitRequested&) {
                return; // A device requested a clean shutdown (e.g. debug-exit).
            }
            break;
        }
        case WHvRunVpExitReasonMemoryAccess: {
            WHV_EMULATOR_STATUS status {};
            hr = WHvEmulatorTryMmioEmulation(m_emulator, this, &exit.VpContext, &exit.MemoryAccess, &status);
            if (consumeCallbackOutcome())
                return;
            if (FAILED(hr))
                throwHresult("WHvEmulatorTryMmioEmulation", hr);
            if (!status.EmulationSuccessful)
                throw std::runtime_error(std::format("MMIO emulation failed (status={:#010x}) at rip {:#x}",
                    status.AsUINT32, exit.VpContext.Rip));
            break;
        }
        case WHvRunVpExitReasonX64MsrAccess:
            handleMsrAccess(exit);
            break;
        case WHvRunVpExitReasonX64Halt:
            // A HLT with interrupts masked can never be woken: treat it as the
            // guest halting (e.g. the PVH serial stub or a firmware shutdown).
            // With interrupts enabled the guest is idling for a device IRQ, so
            // block until one is requested, then re-enter to deliver it.
            if (!(exit.VpContext.Rflags & RflagsInterruptEnable))
                return;
            m_hypervisor.waitForInterrupt();
            kickOutOfHalt();
            break;
        case WHvRunVpExitReasonX64ApicEoi:
            // The guest acknowledged an interrupt; let the I/O APIC clear Remote
            // IRR for any matching level-triggered line.
            m_hypervisor.endOfInterrupt(static_cast<std::uint8_t>(exit.ApicEoi.InterruptVector));
            break;
        case WHvRunVpExitReasonX64InterruptWindow:
        case WHvRunVpExitReasonNone:
            break;
        case WHvRunVpExitReasonCanceled:
            return;
        case WHvRunVpExitReasonUnrecoverableException:
            throw std::runtime_error(std::format("WHPX unrecoverable exception at rip {:#x}", exit.VpContext.Rip));
        case WHvRunVpExitReasonInvalidVpRegisterValue:
            throw std::runtime_error(std::format("WHPX invalid vp register value at rip {:#x}", exit.VpContext.Rip));
        case WHvRunVpExitReasonUnsupportedFeature:
            throw std::runtime_error(std::format("WHPX unsupported feature at rip {:#x}", exit.VpContext.Rip));
        default:
            throw std::runtime_error(std::format("unhandled WHPX exit reason {} at rip {:#x}",
                static_cast<int>(exit.ExitReason), exit.VpContext.Rip));
        }
    }
}

HRESULT CALLBACK WhpxVcpu::onIoPortAccess(VOID* context, WHV_EMULATOR_IO_ACCESS_INFO* access)
{
    auto* vcpu = static_cast<WhpxVcpu*>(context);
    try {
        const auto size = static_cast<std::uint8_t>(access->AccessSize);
        if (access->Direction) {
            if (traceEnabled())
                trace("[trace] IO out port={:#x} size={} value={:#x}\n", access->Port, size, access->Data);
            vcpu->m_ioBus.write(access->Port, size, access->Data);
        } else {
            access->Data = vcpu->m_ioBus.read(access->Port, size);
            if (traceEnabled())
                trace("[trace] IO in port={:#x} size={} value={:#x}\n", access->Port, size, access->Data);
        }
    } catch (const GuestExitRequested&) {
        vcpu->m_guestExitRequested = true;
    } catch (...) {
        vcpu->m_callbackException = std::current_exception();
        return E_FAIL;
    }
    return S_OK;
}

HRESULT CALLBACK WhpxVcpu::onMemoryAccess(VOID* context, WHV_EMULATOR_MEMORY_ACCESS_INFO* access)
{
    auto* vcpu = static_cast<WhpxVcpu*>(context);
    try {
        const auto size = static_cast<std::uint8_t>(access->AccessSize);
        if (access->Direction) {
            std::uint64_t value = 0;
            std::memcpy(&value, access->Data, size);
            if (traceEnabled())
                trace("[trace] MMIO write addr={:#x} len={} value={:#x}\n", access->GpaAddress, size, value);
            vcpu->m_mmioBus.tryWrite(access->GpaAddress, size, value); // Unhandled writes are dropped.
        } else {
            std::uint64_t value = 0;
            if (!vcpu->m_mmioBus.tryRead(access->GpaAddress, size, value))
                value = ~std::uint64_t { 0 }; // Absent device reads as all-ones.
            std::memcpy(access->Data, &value, size);
            if (traceEnabled())
                trace("[trace] MMIO read addr={:#x} len={} value={:#x}\n", access->GpaAddress, size, value);
        }
    } catch (const GuestExitRequested&) {
        vcpu->m_guestExitRequested = true;
    } catch (...) {
        vcpu->m_callbackException = std::current_exception();
        return E_FAIL;
    }
    return S_OK;
}

HRESULT CALLBACK WhpxVcpu::onGetRegisters(VOID* context, const WHV_REGISTER_NAME* names, UINT32 count, WHV_REGISTER_VALUE* values)
{
    auto* vcpu = static_cast<WhpxVcpu*>(context);
    return WHvGetVirtualProcessorRegisters(vcpu->m_partition, vcpu->m_vpIndex, names, count, values);
}

HRESULT CALLBACK WhpxVcpu::onSetRegisters(VOID* context, const WHV_REGISTER_NAME* names, UINT32 count, const WHV_REGISTER_VALUE* values)
{
    auto* vcpu = static_cast<WhpxVcpu*>(context);
    return WHvSetVirtualProcessorRegisters(vcpu->m_partition, vcpu->m_vpIndex, names, count, values);
}

HRESULT CALLBACK WhpxVcpu::onTranslateGva(VOID* context, WHV_GUEST_VIRTUAL_ADDRESS gva, WHV_TRANSLATE_GVA_FLAGS flags, WHV_TRANSLATE_GVA_RESULT_CODE* result, WHV_GUEST_PHYSICAL_ADDRESS* gpa)
{
    auto* vcpu = static_cast<WhpxVcpu*>(context);
    WHV_TRANSLATE_GVA_RESULT translation {};
    HRESULT hr = WHvTranslateGva(vcpu->m_partition, vcpu->m_vpIndex, gva, flags, &translation, gpa);
    if (FAILED(hr))
        return hr;
    *result = translation.ResultCode;
    return S_OK;
}

} // namespace tinyvmm
