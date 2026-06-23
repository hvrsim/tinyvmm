#include "devices/pci/PciHostBridge.h"

namespace tinyvmm {

namespace {

// Mask covering the bits each access width can return, e.g. 0xFF for a byte.
constexpr std::uint32_t widthMask(std::uint8_t size)
{
    return size >= 4 ? 0xffffffffu : (1u << (size * 8)) - 1;
}

} // namespace

std::uint32_t PciHostBridge::ioRead(std::uint16_t port, std::uint8_t size)
{
    if (port >= ConfigAddressPort && port < ConfigDataPort) {
        const unsigned shift = (port - ConfigAddressPort) * 8;
        return (m_configAddress >> shift) & widthMask(size);
    }

    // CONFIG_DATA: report no device present for any address.
    return widthMask(size);
}

void PciHostBridge::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    if (port >= ConfigAddressPort && port < ConfigDataPort) {
        const unsigned shift = (port - ConfigAddressPort) * 8;
        const std::uint32_t mask = widthMask(size) << shift;
        m_configAddress = (m_configAddress & ~mask) | ((value << shift) & mask);
        return;
    }

    // CONFIG_DATA writes are dropped: there are no devices to configure.
}

} // namespace tinyvmm
