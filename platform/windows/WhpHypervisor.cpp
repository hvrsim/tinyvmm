#include "platform/windows/WhpHypervisor.h"

#include "platform/MemoryRegion.h"
#include "platform/windows/WhpVcpu.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <stdexcept>

#if !defined(_M_X64) && !defined(__x86_64__)
#error "platform/windows/WhpHypervisor.cpp implements the x86-64 WHPX backend"
#endif

namespace tinyvmm {

namespace {

    [[nodiscard]] std::string hresultMessage(const char* what, HRESULT result)
    {
        return std::format("{} failed: HRESULT 0x{:08x}", what, static_cast<unsigned>(result));
    }

    void setPartitionProperty(WHV_PARTITION_HANDLE partition, WHV_PARTITION_PROPERTY_CODE code, const void* data, UINT32 size, const char* what)
    {
        WhpHypervisor::check(WHvSetPartitionProperty(partition, code, data, size), what);
    }

    [[nodiscard]] WHV_CAPABILITY queryCapability(WHV_CAPABILITY_CODE code, const char* what)
    {
        WHV_CAPABILITY capability {};
        WhpHypervisor::check(WHvGetCapability(code, &capability, sizeof(capability), nullptr), what);
        return capability;
    }

    [[nodiscard]] WHV_SYNTHETIC_PROCESSOR_FEATURES desiredSyntheticFeatures()
    {
        WHV_SYNTHETIC_PROCESSOR_FEATURES features {};
        features.HypervisorPresent = 1;
        features.Hv1 = 1;
        features.AccessVpRunTimeReg = 1;
        features.AccessPartitionReferenceCounter = 1;
        features.AccessSynicRegs = 1;
        features.AccessSyntheticTimerRegs = 1;
        features.AccessIntrCtrlRegs = 1;
        features.AccessHypercallRegs = 1;
        features.AccessVpIndex = 1;
        features.AccessPartitionReferenceTsc = 1;
        features.AccessGuestIdleReg = 1;
        features.AccessFrequencyRegs = 1;
        features.EnableExtendedGvaRangesForFlushVirtualAddressList = 1;
        features.FastHypercallOutput = 1;
        features.DirectSyntheticTimers = 1;
        features.ExtendedProcessorMasks = 1;
        features.TbFlushHypercalls = 1;
        features.SyntheticClusterIpi = 1;
        features.NotifyLongSpinWait = 1;
        features.SyntheticTimeUnhaltedTimer = 1;
        features.WakeVps = 1;
        features.AccessVpRegs = 1;
        return features;
    }

    [[nodiscard]] WHV_INTERRUPT_TYPE interruptTypeFromMsi(std::uint32_t data)
    {
        const std::uint32_t deliveryMode = (data >> 8) & 0x7u;
        switch (deliveryMode) {
        case 1:
            return WHvX64InterruptTypeLowestPriority;
        case 4:
            return WHvX64InterruptTypeNmi;
        case 5:
            return WHvX64InterruptTypeInit;
        case 6:
            return WHvX64InterruptTypeSipi;
        default:
            return WHvX64InterruptTypeFixed;
        }
    }

    [[nodiscard]] WHV_INTERRUPT_DESTINATION_MODE destinationModeFromMsi(std::uint64_t address)
    {
        constexpr std::uint64_t MsiDestinationModeLogical = 1ull << 2;
        return (address & MsiDestinationModeLogical) != 0
            ? WHvX64InterruptDestinationModeLogical
            : WHvX64InterruptDestinationModePhysical;
    }

    [[nodiscard]] WHV_INTERRUPT_TRIGGER_MODE triggerModeFromMsi(std::uint32_t data)
    {
        constexpr std::uint32_t MsiTriggerModeLevel = 1u << 15;
        return (data & MsiTriggerModeLevel) != 0
            ? WHvX64InterruptTriggerModeLevel
            : WHvX64InterruptTriggerModeEdge;
    }

} // namespace

void WhpHypervisor::check(HRESULT result, const char* what)
{
    if (FAILED(result))
        throw std::runtime_error(hresultMessage(what, result));
}

std::unique_ptr<Hypervisor> WhpHypervisor::create(std::uint32_t cpuCount)
{
    if (cpuCount == 0 || cpuCount > MaxVcpuCount)
        throw std::invalid_argument("WHPX CPU count is out of range");

    const WHV_CAPABILITY presence = queryCapability(WHvCapabilityCodeHypervisorPresent, "WHvGetCapability(HypervisorPresent)");
    if (!presence.HypervisorPresent)
        throw std::runtime_error("WHPX is not available; enable Windows Hypervisor Platform and virtualization support");

    WHV_PARTITION_HANDLE partition = nullptr;
    check(WHvCreatePartition(&partition), "WHvCreatePartition");

    try {
        WHV_PARTITION_PROPERTY property {};
        property.ProcessorCount = cpuCount;
        setPartitionProperty(partition, WHvPartitionPropertyCodeProcessorCount,
            &property, sizeof(property.ProcessorCount), "WHvSetPartitionProperty(ProcessorCount)");

        property = {};
        property.LocalApicEmulationMode = WHvX64LocalApicEmulationModeXApic;
        setPartitionProperty(partition, WHvPartitionPropertyCodeLocalApicEmulationMode,
            &property, sizeof(property.LocalApicEmulationMode), "WHvSetPartitionProperty(LocalApicEmulationMode)");

        property = {};
        property.ExtendedVmExits.X64CpuidExit = 1;
        setPartitionProperty(partition, WHvPartitionPropertyCodeExtendedVmExits,
            &property, sizeof(property.ExtendedVmExits), "WHvSetPartitionProperty(ExtendedVmExits)");

        configureSyntheticProcessorFeatures(partition);

        property = {};
        property.UnimplementedMsrAction = WHvMsrActionIgnoreWriteReadZero;
        setPartitionProperty(partition, WHvPartitionPropertyCodeUnimplementedMsrAction,
            &property, sizeof(property.UnimplementedMsrAction), "WHvSetPartitionProperty(UnimplementedMsrAction)");

        check(WHvSetupPartition(partition), "WHvSetupPartition");
    } catch (...) {
        WHvDeletePartition(partition);
        throw;
    }

    return std::unique_ptr<Hypervisor>(new WhpHypervisor(partition, cpuCount));
}

std::unique_ptr<Hypervisor> createHostHypervisor(std::uint32_t cpuCount)
{
    return WhpHypervisor::create(cpuCount);
}

WhpHypervisor::WhpHypervisor(WHV_PARTITION_HANDLE partition, std::uint32_t cpuCount)
    : m_partition(partition)
    , m_cpuCount(cpuCount)
{
}

WhpHypervisor::~WhpHypervisor()
{
    if (m_partition)
        WHvDeletePartition(m_partition);
}

void WhpHypervisor::configureSyntheticProcessorFeatures(WHV_PARTITION_HANDLE partition)
{
    WHV_CAPABILITY supported = queryCapability(
        WHvCapabilityCodeSyntheticProcessorFeaturesBanks,
        "WHvGetCapability(SyntheticProcessorFeaturesBanks)");

    WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS requested {};
    requested.BanksCount = WHV_SYNTHETIC_PROCESSOR_FEATURES_BANKS_COUNT;
    requested.Bank0.AsUINT64 = desiredSyntheticFeatures().AsUINT64 & supported.SyntheticProcessorFeaturesBanks.Bank0.AsUINT64;
    if (requested.Bank0.AsUINT64 == 0)
        return;

    setPartitionProperty(partition, WHvPartitionPropertyCodeSyntheticProcessorFeaturesBanks,
        &requested, sizeof(requested), "WHvSetPartitionProperty(SyntheticProcessorFeaturesBanks)");
}

void WhpHypervisor::createInterruptController()
{
}

void WhpHypervisor::mapMemory(const MemoryRegion& region)
{
    WHV_MAP_GPA_RANGE_FLAGS flags = WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagExecute;
    if (!region.readOnly)
        flags |= WHvMapGpaRangeFlagWrite;

    std::lock_guard lock(m_partitionMutex);
    check(WHvMapGpaRange(m_partition, region.hostData, region.guestPhysicalBase, region.size, flags), "WHvMapGpaRange");
}

void WhpHypervisor::signalMsi(std::uint64_t address, std::uint32_t data)
{
    WHV_INTERRUPT_CONTROL interrupt {};
    interrupt.Type = interruptTypeFromMsi(data);
    interrupt.DestinationMode = destinationModeFromMsi(address);
    interrupt.TriggerMode = triggerModeFromMsi(data);
    interrupt.Destination = static_cast<UINT32>((address >> 12) & 0xffu);
    interrupt.Vector = data & 0xffu;

    {
        std::lock_guard lock(m_partitionMutex);
        check(WHvRequestInterrupt(m_partition, &interrupt, sizeof(interrupt)), "WHvRequestInterrupt");
    }

    notifyInterrupt();
}

void WhpHypervisor::waitForInterrupt()
{
    std::unique_lock<std::mutex> lock(m_interruptMutex);
    m_interruptWaiters.fetch_add(1, std::memory_order_acq_rel);
    m_interruptCondition.wait_for(lock, std::chrono::milliseconds(100));
    m_interruptWaiters.fetch_sub(1, std::memory_order_acq_rel);
}

void WhpHypervisor::notifyInterrupt()
{
    if (m_interruptWaiters.load(std::memory_order_acquire) != 0)
        m_interruptCondition.notify_all();
}

std::unique_ptr<Vcpu> WhpHypervisor::createVcpu(std::uint32_t id, GuestIoDispatcher& io, const VcpuConfig& config)
{
    if (id >= m_cpuCount)
        throw std::invalid_argument("WHPX vCPU id is outside the partition CPU count");

    check(WHvCreateVirtualProcessor(m_partition, id, 0), "WHvCreateVirtualProcessor");
    return WhpVcpu::create(id, m_partition, io, config, *this);
}

} // namespace tinyvmm
