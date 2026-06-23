#include "devices/pci/PciHostBridge.h"

#include "core/PciDevice.h"

namespace tinyvmm {

namespace {
constexpr std::uint32_t EnableBit = 0x80000000u;
} // namespace

void PciHostBridge::addDevice(std::uint8_t bus, std::uint8_t device, std::uint8_t function, PciDevice& pciDevice)
{
    m_slots.push_back({ bus, device, function, &pciDevice });
}

PciDevice* PciHostBridge::deviceForAddress(std::uint32_t address) const
{
    if ((address & EnableBit) == 0)
        return nullptr;
    const std::uint8_t bus = (address >> 16) & 0xff;
    const std::uint8_t device = (address >> 11) & 0x1f;
    const std::uint8_t function = (address >> 8) & 0x07;
    for (const auto& slot : m_slots) {
        if (slot.bus == bus && slot.device == device && slot.function == function)
            return slot.pciDevice;
    }
    return nullptr;
}

std::uint32_t PciHostBridge::ioRead(std::uint16_t port, std::uint8_t size)
{
    if (port >= ConfigAddressPort && port < ConfigDataPort) {
        const unsigned shift = (port - ConfigAddressPort) * 8;
        return m_configAddress >> shift;
    }

    PciDevice* device = deviceForAddress(m_configAddress);
    if (!device)
        return 0xffffffffu;

    const std::uint16_t offset = (m_configAddress & 0xfc) + (port - ConfigDataPort);
    return device->configRead(offset, size);
}

void PciHostBridge::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    if (port >= ConfigAddressPort && port < ConfigDataPort) {
        // CONFIG_ADDRESS is only meaningfully written as a full dword.
        m_configAddress = value;
        return;
    }

    PciDevice* device = deviceForAddress(m_configAddress);
    if (!device)
        return;

    const std::uint16_t offset = (m_configAddress & 0xfc) + (port - ConfigDataPort);
    device->configWrite(offset, size, value);
}

} // namespace tinyvmm
