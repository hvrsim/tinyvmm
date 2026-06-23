#pragma once

#include "core/IoDevice.h"

#include <cstdint>
#include <vector>

namespace tinyvmm {

class PciDevice;

// The PCI configuration mechanism #1 (CONFIG_ADDRESS at 0xCF8, CONFIG_DATA at
// 0xCFC). Routes configuration accesses to the PCI function registered at a given
// bus/device/function; unpopulated slots read as all-ones (vendor 0xFFFF).
class PciHostBridge final : public IoDevice {
public:
    static constexpr std::uint16_t ConfigAddressPort = 0xcf8;
    static constexpr std::uint16_t ConfigDataPort = 0xcfc;
    static constexpr std::uint16_t LastPort = 0xcff;

    void addDevice(std::uint8_t bus, std::uint8_t device, std::uint8_t function, PciDevice& pciDevice);

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    struct Slot {
        std::uint8_t bus;
        std::uint8_t device;
        std::uint8_t function;
        PciDevice* pciDevice;
    };

    [[nodiscard]] PciDevice* deviceForAddress(std::uint32_t address) const;

    std::uint32_t m_configAddress { 0 };
    std::vector<Slot> m_slots;
};

} // namespace tinyvmm
