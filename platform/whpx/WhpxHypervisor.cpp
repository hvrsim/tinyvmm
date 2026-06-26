#include "platform/whpx/WhpxHypervisor.h"

#include "core/IoBus.h"
#include "core/Logging.h"
#include "core/MemoryRegion.h"
#include "core/MmioBus.h"
#include "platform/whpx/WhpxVcpu.h"

#include <algorithm>
#include <chrono>
#include <format>
#include <stdexcept>
#include <string>

namespace tinyvmm {

namespace {

    constexpr std::uint32_t CpuidTscFrequencyLeaf = 0x15;
    constexpr std::uint32_t CpuidProcessorFrequencyLeaf = 0x16;
    constexpr std::size_t GpaMappingChunkSize = 128ull * 1024 * 1024;
    [[noreturn]] void throwHresult(const char* what, HRESULT hr)
    {
        throw std::runtime_error(std::format("{} failed (hr={:#010x})", what, static_cast<std::uint32_t>(hr)));
    }

    std::uint32_t nearestMHz(std::uint64_t frequencyHz)
    {
        return static_cast<std::uint32_t>((frequencyHz + 500000ull) / 1000000ull);
    }

    std::uint64_t processorClockFrequency()
    {
        WHV_CAPABILITY frequency {};
        UINT32 written = 0;
        const HRESULT hr = WHvGetCapability(WHvCapabilityCodeProcessorClockFrequency, &frequency, sizeof(frequency), &written);
        if (FAILED(hr))
            throwHresult("WHvGetCapability(ProcessorClockFrequency)", hr);
        return static_cast<std::uint64_t>(frequency.ProcessorClockFrequency);
    }

    void setBasicPartitionProperties(WHV_PARTITION_HANDLE partition)
    {
        WHV_PARTITION_PROPERTY property {};
        property.ProcessorCount = 1;
        HRESULT hr = WHvSetPartitionProperty(partition, WHvPartitionPropertyCodeProcessorCount, &property, sizeof(property));
        if (FAILED(hr))
            throwHresult("WHvSetPartitionProperty(ProcessorCount)", hr);

        WHV_X64_LOCAL_APIC_EMULATION_MODE apicMode = WHvX64LocalApicEmulationModeXApic;
        hr = WHvSetPartitionProperty(partition, WHvPartitionPropertyCodeLocalApicEmulationMode, &apicMode, sizeof(apicMode));
        if (FAILED(hr))
            throwHresult("WHvSetPartitionProperty(LocalApicEmulationMode)", hr);
    }

    void setMsrExitHandling(WHV_PARTITION_HANDLE partition)
    {
        WHV_EXTENDED_VM_EXITS exits {};
        exits.X64MsrExit = 1;
        HRESULT hr = WHvSetPartitionProperty(partition, WHvPartitionPropertyCodeExtendedVmExits, &exits, sizeof(exits));
        if (FAILED(hr))
            throwHresult("WHvSetPartitionProperty(ExtendedVmExits)", hr);

        WHV_X64_MSR_EXIT_BITMAP bitmap {};
        bitmap.UnhandledMsrs = 1;
        hr = WHvSetPartitionProperty(partition, WHvPartitionPropertyCodeX64MsrExitBitmap, &bitmap, sizeof(bitmap));
        if (FAILED(hr))
            throwHresult("WHvSetPartitionProperty(X64MsrExitBitmap)", hr);
    }

    void setStandardTscFrequencyCpuid(WHV_PARTITION_HANDLE partition, std::uint64_t frequencyHz)
    {
        const std::uint32_t baseMHz = nearestMHz(frequencyHz);
        const WHV_X64_CPUID_RESULT cpuidResults[] = {
            {
                .Function = CpuidTscFrequencyLeaf,
                .Reserved = {},
                .Eax = 1,
                .Ebx = static_cast<std::uint32_t>(frequencyHz / 1000),
                .Ecx = 1000,
                .Edx = 0,
            },
            {
                .Function = CpuidProcessorFrequencyLeaf,
                .Reserved = {},
                .Eax = baseMHz,
                .Ebx = baseMHz,
                .Ecx = 0,
                .Edx = 0,
            },
        };

        const HRESULT hr = WHvSetPartitionProperty(partition, WHvPartitionPropertyCodeCpuidResultList, cpuidResults, sizeof(cpuidResults));
        if (FAILED(hr))
            throwHresult("WHvSetPartitionProperty(CpuidResultList)", hr);
    }

    WHV_PARTITION_HANDLE createPartitionHandle()
    {
        WHV_PARTITION_HANDLE partition = nullptr;
        const HRESULT hr = WHvCreatePartition(&partition);
        if (FAILED(hr))
            throwHresult("WHvCreatePartition", hr);
        return partition;
    }

    WHV_PARTITION_HANDLE createConfiguredPartition()
    {
        WHV_PARTITION_HANDLE partition = createPartitionHandle();
        try {
            setBasicPartitionProperties(partition);
            setStandardTscFrequencyCpuid(partition, processorClockFrequency());
            setMsrExitHandling(partition);

            const HRESULT hr = WHvSetupPartition(partition);
            if (FAILED(hr))
                throwHresult("WHvSetupPartition", hr);
        } catch (...) {
            WHvDeletePartition(partition);
            throw;
        }
        return partition;
    }

} // namespace

std::unique_ptr<Hypervisor> WhpxHypervisor::create()
{
    WHV_CAPABILITY capability {};
    UINT32 written = 0;
    HRESULT hr = WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &capability, sizeof(capability), &written);
    if (FAILED(hr) || !capability.HypervisorPresent)
        throw std::runtime_error("the Windows Hypervisor Platform is not available (enable the 'Windows Hypervisor Platform' feature)");

    WHV_PARTITION_HANDLE partition = createConfiguredPartition();

    return std::unique_ptr<Hypervisor>(new WhpxHypervisor(partition));
}

WhpxHypervisor::WhpxHypervisor(WHV_PARTITION_HANDLE partition)
    : m_partition(partition)
    , m_ioApic(*this)
    , m_pit(*this)
{
}

WhpxHypervisor::~WhpxHypervisor()
{
    // The PIT's interrupt thread delivers through the partition, so stop it
    // before tearing the partition down.
    m_pit.stop();
    if (m_partition)
        WHvDeletePartition(m_partition);
}

void WhpxHypervisor::createInterruptController()
{
    // The local APIC is always emulated by WHPX (enabled in create()); the
    // I/O APIC and 8254 PIT are registered on their buses when the first vCPU is
    // created. Together they mirror KVM's KVM_CREATE_IRQCHIP + KVM_CREATE_PIT2.
    m_interruptControllerEnabled = true;
}

void WhpxHypervisor::mapMemory(const MemoryRegion& region)
{
    WHV_MAP_GPA_RANGE_FLAGS flags = WHvMapGpaRangeFlagRead | WHvMapGpaRangeFlagExecute;
    if (!region.readOnly)
        flags |= WHvMapGpaRangeFlagWrite;

    std::size_t offset = 0;
    while (offset < region.size) {
        const std::size_t chunkSize = std::min<std::size_t>(GpaMappingChunkSize, region.size - offset);
        HRESULT hr = WHvMapGpaRange(m_partition, region.hostData + offset, region.guestPhysicalBase + offset, chunkSize, flags);
        if (FAILED(hr))
            throw std::runtime_error(std::format("WHvMapGpaRange(gpa={:#x}, size={:#x}) failed (hr={:#010x})",
                region.guestPhysicalBase + offset, chunkSize, static_cast<std::uint32_t>(hr)));
        offset += chunkSize;
    }
}

std::unique_ptr<Vcpu> WhpxHypervisor::createVcpu(IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config)
{
    HRESULT hr = WHvCreateVirtualProcessor(m_partition, 0, 0);
    if (FAILED(hr))
        throwHresult("WHvCreateVirtualProcessor", hr);

    if (m_interruptControllerEnabled && !m_devicesRegistered) {
        mmioBus.registerDevice(WhpxIoApic::BaseAddress, WhpxIoApic::WindowSize, m_ioApic);
        ioBus.registerDevice(WhpxPit::BasePort, WhpxPit::LastPort, m_pit);
        ioBus.registerDevice(WhpxPit::SpeakerPort, WhpxPit::SpeakerPort, m_pit);
        m_devicesRegistered = true;
    }

    return WhpxVcpu::create(*this, 0, ioBus, mmioBus, config);
}

// Injects a message-signalled interrupt by translating the address/data pair the
// guest programmed into the device's MSI-X table (or the I/O APIC's redirection
// entry) into a WHvRequestInterrupt request, which the in-hypervisor local APIC
// routes to the destination vCPU. The request also wakes a halted vCPU.
void WhpxHypervisor::signalMsi(std::uint64_t address, std::uint32_t data)
{
    WHV_INTERRUPT_CONTROL interrupt {};
    interrupt.Type = (data >> 8) & 0x7; // Delivery mode -> WHV_INTERRUPT_TYPE.
    interrupt.DestinationMode = (address >> 2) & 0x1; // 0 physical, 1 logical.
    interrupt.TriggerMode = (data >> 15) & 0x1; // 0 edge, 1 level.
    interrupt.Destination = static_cast<UINT32>((address >> 12) & 0xff);
    interrupt.Vector = data & 0xff;

    HRESULT hr = WHvRequestInterrupt(m_partition, &interrupt, sizeof(interrupt));
    if (FAILED(hr))
        throwHresult("WHvRequestInterrupt", hr);

    notifyInterrupt();
}

void WhpxHypervisor::setIrqLine(std::uint8_t irq, bool asserted)
{
    // Apply the same ISA-IRQ-to-GSI wiring the guest's ACPI MADT advertises: ISA
    // IRQ 0 (the PIT) is routed to I/O APIC pin 2, every other ISA IRQ maps
    // identically. The I/O APIC then synthesizes the matching MSI (signalMsi).
    const std::uint8_t gsi = (irq == 0) ? 2 : irq;
    m_ioApic.setIrqLine(gsi, asserted);
}

void WhpxHypervisor::notifyInterrupt()
{
    {
        std::lock_guard<std::mutex> lock(m_interruptMutex);
        m_interruptPending = true;
    }
    m_interruptCondition.notify_one();
}

void WhpxHypervisor::waitForInterrupt()
{
    // Block until a device requests an interrupt, but wake periodically as a
    // safety net so a halted vCPU can never be stranded by a missed wake-up.
    std::unique_lock<std::mutex> lock(m_interruptMutex);
    m_interruptCondition.wait_for(lock, std::chrono::milliseconds(100), [this] { return m_interruptPending; });
    m_interruptPending = false;
}

} // namespace tinyvmm
