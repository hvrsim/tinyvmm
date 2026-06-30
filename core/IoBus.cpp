#include "core/IoBus.h"

#include "core/IoDevice.h"
#include "core/Logging.h"

#include <stdexcept>

namespace tinyvmm {

void IoBus::registerDevice(std::uint16_t firstPort, std::uint16_t lastPort, IoDevice& device)
{
    if (m_frozen.load(std::memory_order_acquire))
        throw std::logic_error("cannot register an I/O device after the bus is frozen");
    m_mappings.push_back({ firstPort, lastPort, &device });
}

void IoBus::freeze()
{
    m_frozen.store(true, std::memory_order_release);
}

IoDevice* IoBus::deviceForPort(std::uint16_t port) const
{
    for (const auto& mapping : m_mappings) {
        if (port >= mapping.firstPort && port <= mapping.lastPort)
            return mapping.device;
    }
    return nullptr;
}

std::uint32_t IoBus::read(std::uint16_t port, std::uint8_t size) const
{
    if (IoDevice* device = deviceForPort(port))
        return device->ioRead(port, size);

    logWarning("unhandled I/O read from port {:#06x}", port);
    return 0xffffffffu;
}

void IoBus::write(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    if (IoDevice* device = deviceForPort(port)) {
        device->ioWrite(port, size, value);
        return;
    }

    logWarning("unhandled I/O write {:#x} to port {:#06x}", value, port);
}

} // namespace tinyvmm
