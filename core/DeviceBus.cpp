#include "core/DeviceBus.h"

#include "core/Device.h"
#include "platform/Logging.h"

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
    m_frozen.store(true, std::memory_order_release);
}

IoDevice* DeviceBus::deviceForPort(std::uint16_t port) const
{
    for (const auto& mapping : m_ioMappings) {
        if (port >= mapping.firstPort && port <= mapping.lastPort)
            return mapping.device;
    }
    return nullptr;
}

const DeviceBus::MmioMapping* DeviceBus::mappingForAddress(std::uint64_t address) const
{
    for (const auto& mapping : m_mmioMappings) {
        if (address >= mapping.base && address < mapping.base + mapping.size)
            return &mapping;
    }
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
