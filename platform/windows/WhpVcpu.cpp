#include "platform/windows/WhpVcpu.h"

#include "platform/windows/WhpHypervisor.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <stdexcept>
#include <string>

#if !defined(_M_X64) && !defined(__x86_64__)
#error "platform/windows/WhpVcpu.cpp implements the x86-64 WHPX vCPU"
#endif

namespace tinyvmm {

namespace {

    constexpr std::uint64_t BootGdtStart = 0x500;
    constexpr std::uint64_t BootIdtStart = 0x520;
    constexpr std::size_t BootGdtBytes = 4 * sizeof(std::uint64_t);
    constexpr std::uint64_t RflagsInterruptEnable = 1ull << 9;

    [[nodiscard]] std::string hresultMessage(const char* what, HRESULT result)
    {
        return std::format("{} failed: HRESULT 0x{:08x}", what, static_cast<unsigned>(result));
    }

    [[nodiscard]] WHV_X64_SEGMENT_REGISTER segment(
        std::uint64_t base, std::uint32_t limit, std::uint16_t selector,
        std::uint8_t type, bool nonSystem, bool longMode, bool defaultSize, bool granularity)
    {
        WHV_X64_SEGMENT_REGISTER value {};
        value.Base = base;
        value.Limit = limit;
        value.Selector = selector;
        value.SegmentType = type;
        value.NonSystemSegment = nonSystem ? 1 : 0;
        value.DescriptorPrivilegeLevel = 0;
        value.Present = 1;
        value.Long = longMode ? 1 : 0;
        value.Default = defaultSize ? 1 : 0;
        value.Granularity = granularity ? 1 : 0;
        return value;
    }

    [[nodiscard]] WHV_X64_TABLE_REGISTER table(std::uint64_t base, std::uint16_t limit)
    {
        WHV_X64_TABLE_REGISTER value {};
        value.Base = base;
        value.Limit = limit;
        return value;
    }

    [[nodiscard]] std::uint32_t topologyShift(std::uint32_t cpuCount)
    {
        std::uint32_t shift = 0;
        std::uint32_t capacity = 1;
        while (capacity < cpuCount) {
            ++shift;
            capacity <<= 1;
        }
        return shift;
    }

    void configureLeaf1(WHV_X64_CPUID_ACCESS_CONTEXT cpuid, std::uint32_t vcpuId, std::uint32_t vcpuCount,
        std::uint64_t& rax, std::uint64_t& rbx, std::uint64_t& rcx, std::uint64_t& rdx)
    {
        const std::uint32_t logicalProcessors = std::min<std::uint32_t>(vcpuCount, MaxVcpuCount);
        rax = cpuid.DefaultResultRax;
        rbx = (cpuid.DefaultResultRbx & 0x0000ffffu)
            | ((logicalProcessors & 0xffu) << 16)
            | ((vcpuId & 0xffu) << 24);
        rcx = cpuid.DefaultResultRcx;
        rcx |= 1ull << 31; // Hypervisor-present; WHPX supplies the 0x40000000 leaves.
        rdx = cpuid.DefaultResultRdx;
        if (vcpuCount > 1)
            rdx |= 1u << 28; // HTT: CPUID leaf 1 EBX[23:16] is valid.
    }

    void configureTopologyLeaf(std::uint32_t subleaf, std::uint32_t vcpuId, std::uint32_t vcpuCount,
        std::uint64_t& rax, std::uint64_t& rbx, std::uint64_t& rcx, std::uint64_t& rdx)
    {
        switch (subleaf) {
        case 0:
            rax = 0;
            rbx = 1;
            rcx = subleaf | (1u << 8); // SMT level, one thread per core.
            rdx = vcpuId;
            break;
        case 1:
            rax = topologyShift(vcpuCount);
            rbx = vcpuCount;
            rcx = subleaf | (2u << 8); // Core level.
            rdx = vcpuId;
            break;
        default:
            rax = 0;
            rbx = 0;
            rcx = subleaf;
            rdx = vcpuId;
            break;
        }
    }

} // namespace

void WhpVcpu::check(HRESULT result, const char* what)
{
    if (FAILED(result))
        throw std::runtime_error(hresultMessage(what, result));
}

std::unique_ptr<Vcpu> WhpVcpu::create(
    std::uint32_t id, WHV_PARTITION_HANDLE partition, GuestIoDispatcher& io,
    const VcpuConfig& config, WhpHypervisor& hypervisor)
{
    std::unique_ptr<WhpVcpu> vcpu(new WhpVcpu(id, partition, io, hypervisor));
    vcpu->createEmulator();
    vcpu->setupInitialState(config);
    return vcpu;
}

WhpVcpu::WhpVcpu(std::uint32_t id, WHV_PARTITION_HANDLE partition, GuestIoDispatcher& io, WhpHypervisor& hypervisor)
    : m_id(id)
    , m_partition(partition)
    , m_io(io)
    , m_hypervisor(hypervisor)
{
}

WhpVcpu::~WhpVcpu()
{
    if (m_emulator)
        WHvEmulatorDestroyEmulator(m_emulator);
    if (m_partition)
        WHvDeleteVirtualProcessor(m_partition, m_id);
}

void WhpVcpu::createEmulator()
{
    WHV_EMULATOR_CALLBACKS callbacks {};
    callbacks.Size = sizeof(callbacks);
    callbacks.WHvEmulatorIoPortCallback = emulatorIoPortCallback;
    callbacks.WHvEmulatorMemoryCallback = emulatorMemoryCallback;
    callbacks.WHvEmulatorGetVirtualProcessorRegisters = emulatorGetRegistersCallback;
    callbacks.WHvEmulatorSetVirtualProcessorRegisters = emulatorSetRegistersCallback;
    callbacks.WHvEmulatorTranslateGvaPage = emulatorTranslateGvaPageCallback;
    check(WHvEmulatorCreateEmulator(&callbacks, &m_emulator), "WHvEmulatorCreateEmulator");
}

void WhpVcpu::setupInitialState(const VcpuConfig& config)
{
    if (m_id == 0) {
        switch (config.bootMode) {
        case CpuBootMode::FlatRealMode:
            setupFlatRealMode();
            break;
        case CpuBootMode::ResetVector:
            break;
        case CpuBootMode::Pvh32:
            setupPvh(config.entryPoint, config.bootInfoAddress);
            break;
        }
        return;
    }

    suspendUntilStartupIpi();
}

void WhpVcpu::setupFlatRealMode()
{
    const std::array<WHV_REGISTER_NAME, 6> names {
        WHvX64RegisterCs,
        WHvX64RegisterRip,
        WHvX64RegisterRflags,
        WHvX64RegisterCr0,
        WHvX64RegisterCr4,
        WHvX64RegisterEfer,
    };
    std::array<WHV_REGISTER_VALUE, names.size()> values {};
    values[0].Segment = segment(0, 0xffff, 0, 0xb, true, false, false, false);
    values[1].Reg64 = 0;
    values[2].Reg64 = 0x2;
    values[3].Reg64 = 0;
    values[4].Reg64 = 0;
    values[5].Reg64 = 0;
    setRegisters(names.data(), static_cast<UINT32>(names.size()), values.data());
}

void WhpVcpu::setupPvh(std::uint64_t entryPoint, std::uint64_t bootInfoAddress)
{
    const WHV_X64_SEGMENT_REGISTER code = segment(0, 0xffffffffu, 0x08, 0xb, true, false, true, true);
    const WHV_X64_SEGMENT_REGISTER data = segment(0, 0xffffffffu, 0x10, 0x3, true, false, true, true);
    const WHV_X64_SEGMENT_REGISTER task = segment(0, 0x67, 0x18, 0xb, false, false, true, false);

    const std::array<WHV_REGISTER_NAME, 16> names {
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
        WHvX64RegisterRsp,
        WHvX64RegisterRflags,
    };

    std::array<WHV_REGISTER_VALUE, names.size()> values {};
    values[0].Segment = code;
    values[1].Segment = data;
    values[2].Segment = data;
    values[3].Segment = data;
    values[4].Segment = data;
    values[5].Segment = data;
    values[6].Segment = task;
    values[7].Table = table(BootGdtStart, static_cast<std::uint16_t>(BootGdtBytes - 1));
    values[8].Table = table(BootIdtStart, sizeof(std::uint64_t) - 1);
    values[9].Reg64 = 0x1; // CR0.PE only, matching the PVH 32-bit entry state.
    values[10].Reg64 = 0;
    values[11].Reg64 = 0;
    values[12].Reg64 = entryPoint;
    values[13].Reg64 = bootInfoAddress;
    values[14].Reg64 = 0;
    values[15].Reg64 = 0x2;
    setRegisters(names.data(), static_cast<UINT32>(names.size()), values.data());
}

void WhpVcpu::suspendUntilStartupIpi()
{
    const std::array<WHV_REGISTER_NAME, 1> names {
        WHvRegisterInternalActivityState,
    };
    std::array<WHV_REGISTER_VALUE, names.size()> values {};
    values[0].InternalActivity.StartupSuspend = 1;
    setRegisters(names.data(), static_cast<UINT32>(names.size()), values.data());
}

void WhpVcpu::setRegisters(const WHV_REGISTER_NAME* names, UINT32 count, const WHV_REGISTER_VALUE* values)
{
    check(WHvSetVirtualProcessorRegisters(m_partition, m_id, names, count, values), "WHvSetVirtualProcessorRegisters");
}

void WhpVcpu::getRegisters(const WHV_REGISTER_NAME* names, UINT32 count, WHV_REGISTER_VALUE* values)
{
    check(WHvGetVirtualProcessorRegisters(m_partition, m_id, names, count, values), "WHvGetVirtualProcessorRegisters");
}

std::uint64_t WhpVcpu::instructionPointer() const
{
    WHV_REGISTER_NAME name = WHvX64RegisterRip;
    WHV_REGISTER_VALUE value {};
    if (FAILED(WHvGetVirtualProcessorRegisters(m_partition, m_id, &name, 1, &value)))
        return 0;
    return value.Reg64;
}

bool WhpVcpu::interruptsEnabled(const WHV_VP_EXIT_CONTEXT& context) const
{
    return (context.Rflags & RflagsInterruptEnable) != 0;
}

void WhpVcpu::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    WHvCancelRunVirtualProcessor(m_partition, m_id, 0);
}

void WhpVcpu::run()
{
    for (;;) {
        if (m_stopRequested.load(std::memory_order_acquire))
            return;

        WHV_RUN_VP_EXIT_CONTEXT exit {};
        const HRESULT runResult = WHvRunVirtualProcessor(m_partition, m_id, &exit, sizeof(exit));
        if (FAILED(runResult)) {
            if (m_stopRequested.load(std::memory_order_acquire))
                return;
            check(runResult, "WHvRunVirtualProcessor");
        }

        if (m_stopRequested.load(std::memory_order_acquire))
            return;

        switch (exit.ExitReason) {
        case WHvRunVpExitReasonX64IoPortAccess: {
            WHV_EMULATOR_STATUS status {};
            const HRESULT result = WHvEmulatorTryIoEmulation(m_emulator, this, &exit.VpContext, &exit.IoPortAccess, &status);
            rethrowCallbackException();
            check(result, "WHvEmulatorTryIoEmulation");
            if (!status.EmulationSuccessful)
                throw std::runtime_error("WHPX I/O emulation failed with status " + std::to_string(status.AsUINT32));
            break;
        }
        case WHvRunVpExitReasonMemoryAccess: {
            WHV_EMULATOR_STATUS status {};
            const HRESULT result = WHvEmulatorTryMmioEmulation(m_emulator, this, &exit.VpContext, &exit.MemoryAccess, &status);
            rethrowCallbackException();
            check(result, "WHvEmulatorTryMmioEmulation");
            if (!status.EmulationSuccessful) {
                throw std::runtime_error("WHPX MMIO emulation failed with status " + std::to_string(status.AsUINT32)
                    + " at gpa " + std::to_string(exit.MemoryAccess.Gpa));
            }
            break;
        }
        case WHvRunVpExitReasonX64Cpuid:
            handleCpuid(exit.CpuidAccess, exit.VpContext);
            break;
        case WHvRunVpExitReasonX64Halt:
            if (!interruptsEnabled(exit.VpContext))
                return;
            m_hypervisor.waitForInterrupt();
            break;
        case WHvRunVpExitReasonX64ApicEoi:
            break;
        case WHvRunVpExitReasonCanceled:
            if (m_stopRequested.load(std::memory_order_acquire))
                return;
            break;
        case WHvRunVpExitReasonUnrecoverableException:
            throw std::runtime_error("WHPX unrecoverable guest exception at rip " + std::to_string(exit.VpContext.Rip));
        case WHvRunVpExitReasonInvalidVpRegisterValue:
            throw std::runtime_error("WHPX rejected a virtual processor register at rip " + std::to_string(exit.VpContext.Rip));
        case WHvRunVpExitReasonUnsupportedFeature:
            throw std::runtime_error("WHPX guest used an unsupported processor feature at rip " + std::to_string(exit.VpContext.Rip));
        default:
            throw std::runtime_error("unhandled WHPX exit reason " + std::to_string(exit.ExitReason)
                + " at rip " + std::to_string(instructionPointer()));
        }
    }
}

void WhpVcpu::handleCpuid(const WHV_X64_CPUID_ACCESS_CONTEXT& cpuid, const WHV_VP_EXIT_CONTEXT& context)
{
    std::uint64_t rax = cpuid.DefaultResultRax;
    std::uint64_t rbx = cpuid.DefaultResultRbx;
    std::uint64_t rcx = cpuid.DefaultResultRcx;
    std::uint64_t rdx = cpuid.DefaultResultRdx;

    const std::uint32_t function = static_cast<std::uint32_t>(cpuid.Rax);
    const std::uint32_t subleaf = static_cast<std::uint32_t>(cpuid.Rcx);
    if (function == 0x1)
        configureLeaf1(cpuid, m_id, m_hypervisor.cpuCount(), rax, rbx, rcx, rdx);
    else if (function == 0xb || function == 0x1f)
        configureTopologyLeaf(subleaf, m_id, m_hypervisor.cpuCount(), rax, rbx, rcx, rdx);

    const std::array<WHV_REGISTER_NAME, 5> names {
        WHvX64RegisterRax,
        WHvX64RegisterRbx,
        WHvX64RegisterRcx,
        WHvX64RegisterRdx,
        WHvX64RegisterRip,
    };
    std::array<WHV_REGISTER_VALUE, names.size()> values {};
    values[0].Reg64 = rax;
    values[1].Reg64 = rbx;
    values[2].Reg64 = rcx;
    values[3].Reg64 = rdx;
    values[4].Reg64 = context.Rip + context.InstructionLength;
    setRegisters(names.data(), static_cast<UINT32>(names.size()), values.data());
}

HRESULT WhpVcpu::emulateIo(WHV_EMULATOR_IO_ACCESS_INFO& access)
{
    try {
        if (access.AccessSize != 1 && access.AccessSize != 2 && access.AccessSize != 4)
            return E_INVALIDARG;
        const std::uint8_t size = static_cast<std::uint8_t>(access.AccessSize);
        if (access.Direction != 0) {
            m_io.ioWrite(access.Port, size, access.Data);
        } else {
            access.Data = m_io.ioRead(access.Port, size);
        }
        return S_OK;
    } catch (...) {
        m_callbackException = std::current_exception();
        return E_FAIL;
    }
}

HRESULT WhpVcpu::emulateMemory(WHV_EMULATOR_MEMORY_ACCESS_INFO& access)
{
    try {
        std::uint64_t value = 0;
        if (access.Direction != 0) {
            std::memcpy(&value, access.Data, access.AccessSize);
            static_cast<void>(m_io.mmioWrite(access.GpaAddress, access.AccessSize, value));
        } else {
            if (!m_io.mmioRead(access.GpaAddress, access.AccessSize, value))
                value = ~std::uint64_t { 0 };
            std::memcpy(access.Data, &value, access.AccessSize);
        }
        return S_OK;
    } catch (...) {
        m_callbackException = std::current_exception();
        return E_FAIL;
    }
}

void WhpVcpu::rethrowCallbackException()
{
    if (!m_callbackException)
        return;
    std::exception_ptr exception = m_callbackException;
    m_callbackException = nullptr;
    std::rethrow_exception(exception);
}

HRESULT CALLBACK WhpVcpu::emulatorIoPortCallback(VOID* context, WHV_EMULATOR_IO_ACCESS_INFO* access)
{
    return static_cast<WhpVcpu*>(context)->emulateIo(*access);
}

HRESULT CALLBACK WhpVcpu::emulatorMemoryCallback(VOID* context, WHV_EMULATOR_MEMORY_ACCESS_INFO* access)
{
    return static_cast<WhpVcpu*>(context)->emulateMemory(*access);
}

HRESULT CALLBACK WhpVcpu::emulatorGetRegistersCallback(VOID* context, const WHV_REGISTER_NAME* names, UINT32 count, WHV_REGISTER_VALUE* values)
{
    auto* vcpu = static_cast<WhpVcpu*>(context);
    return WHvGetVirtualProcessorRegisters(vcpu->m_partition, vcpu->m_id, names, count, values);
}

HRESULT CALLBACK WhpVcpu::emulatorSetRegistersCallback(VOID* context, const WHV_REGISTER_NAME* names, UINT32 count, const WHV_REGISTER_VALUE* values)
{
    auto* vcpu = static_cast<WhpVcpu*>(context);
    return WHvSetVirtualProcessorRegisters(vcpu->m_partition, vcpu->m_id, names, count, values);
}

HRESULT CALLBACK WhpVcpu::emulatorTranslateGvaPageCallback(VOID* context, WHV_GUEST_VIRTUAL_ADDRESS gva, WHV_TRANSLATE_GVA_FLAGS flags, WHV_TRANSLATE_GVA_RESULT_CODE* result, WHV_GUEST_PHYSICAL_ADDRESS* gpa)
{
    auto* vcpu = static_cast<WhpVcpu*>(context);
    WHV_TRANSLATE_GVA_RESULT translation {};
    const HRESULT hr = WHvTranslateGva(vcpu->m_partition, vcpu->m_id, gva, flags, &translation, gpa);
    *result = translation.ResultCode;
    return hr;
}

} // namespace tinyvmm
