#include "core/DeviceBus.h"

#include "core/Device.h"
#include "platform/Logging.h"

#include <algorithm>
#include <stdexcept>

namespace tinyvmm {

void DeviceBus::registerIoDevice(std::uint16_t firstPort, std::uint16_t lastPort, IoDevice& device)
{
    if (m_frozen.load(std::memory_order_acquire))
        throw std::logic_error("cannot register an I/O device after the bus is frozen");
    m_ioMappings.push_back({ firstPort, lastPort, &device });
}

void DeviceBus::registerMmioDevice(std::uint64_t base, std::uint64_t size, MmioDevice& device)
{
    if (m_frozen.load(std::memory_order_acquire))
        throw std::logic_error("cannot register an MMIO device after the bus is frozen");
    m_mmioMappings.push_back({ base, size, &device });
}

void DeviceBus::freeze()
{
    // Sort both tables by start address so a trapped access can be resolved with
    // a binary search instead of a linear scan. The registered ranges are
    // disjoint — each device owns a distinct port or physical-address window — so
    // the last range starting at or before the target is the only one that can
    // contain it. This is the sorted range-map that cloud-hypervisor and
    // Firecracker use for their device bus, laid out contiguously for cache
    // friendliness rather than in a node-based tree.
    std::sort(m_ioMappings.begin(), m_ioMappings.end(),
        [](const IoMapping& a, const IoMapping& b) { return a.firstPort < b.firstPort; });
    std::sort(m_mmioMappings.begin(), m_mmioMappings.end(),
        [](const MmioMapping& a, const MmioMapping& b) { return a.base < b.base; });
    m_frozen.store(true, std::memory_order_release);
}

IoDevice* DeviceBus::deviceForPort(std::uint16_t port) const
{
    // Find the first range that starts strictly after the port, step back to the
    // only candidate, and confirm the port falls within it.
    const auto candidate = std::upper_bound(m_ioMappings.begin(), m_ioMappings.end(), port,
        [](std::uint16_t value, const IoMapping& mapping) { return value < mapping.firstPort; });
    if (candidate == m_ioMappings.begin())
        return nullptr;
    const IoMapping& mapping = *(candidate - 1);
    if (port <= mapping.lastPort)
        return mapping.device;
    return nullptr;
}

const DeviceBus::MmioMapping* DeviceBus::mappingForAddress(std::uint64_t address) const
{
    const auto candidate = std::upper_bound(m_mmioMappings.begin(), m_mmioMappings.end(), address,
        [](std::uint64_t value, const MmioMapping& mapping) { return value < mapping.base; });
    if (candidate == m_mmioMappings.begin())
        return nullptr;
    const MmioMapping& mapping = *(candidate - 1);
    if (address < mapping.base + mapping.size)
        return &mapping;
    return nullptr;
}

std::uint32_t DeviceBus::ioRead(std::uint16_t port, std::uint8_t size)
{
    if (IoDevice* device = deviceForPort(port))
        return device->ioRead(port, size);

    logWarning("unhandled I/O read from port {:#06x}", port);
    return 0xffffffffu;
}

void DeviceBus::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    if (IoDevice* device = deviceForPort(port)) {
        device->ioWrite(port, size, value);
        return;
    }

    logWarning("unhandled I/O write {:#x} to port {:#06x}", value, port);
}

bool DeviceBus::mmioRead(std::uint64_t address, std::uint8_t size, std::uint64_t& value)
{
    const MmioMapping* mapping = mappingForAddress(address);
    if (!mapping)
        return false;
    value = mapping->device->mmioRead(address - mapping->base, size);
    return true;
}

bool DeviceBus::mmioWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value)
{
    const MmioMapping* mapping = mappingForAddress(address);
    if (!mapping)
        return false;
    mapping->device->mmioWrite(address - mapping->base, size, value);
    return true;
}

} // namespace tinyvmm
