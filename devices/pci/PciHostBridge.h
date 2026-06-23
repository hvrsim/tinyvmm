#pragma once

#include "core/IoDevice.h"

#include <cstdint>

namespace tinyvmm {

// The PCI configuration mechanism #1 (CONFIG_ADDRESS at 0xCF8, CONFIG_DATA at
// 0xCFC), as used by the i440FX host bridge. No PCI devices are modelled yet, so
// every configuration read returns all-ones (vendor ID 0xFFFF = device absent),
// which lets guest firmware enumerate the bus and find it empty.
class PciHostBridge final : public IoDevice {
public:
    static constexpr std::uint16_t ConfigAddressPort = 0xcf8;
    static constexpr std::uint16_t ConfigDataPort = 0xcfc;
    static constexpr std::uint16_t LastPort = 0xcff;

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    std::uint32_t m_configAddress { 0 };
};

} // namespace tinyvmm
