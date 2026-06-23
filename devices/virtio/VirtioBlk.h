#pragma once

#include "core/MmioDevice.h"
#include "core/PciDevice.h"

#include <array>
#include <cstdint>
#include <fstream>
#include <span>
#include <string>
#include <string_view>

namespace tinyvmm {

// A modern virtio-pci (virtio 1.0) block device. It presents a PCI function
// (vendor 0x1AF4, device 0x1042) whose single 64-bit MMIO BAR carries the virtio
// common-config, notify, ISR and device-config structures. The split virtqueue
// is processed synchronously when the driver writes the notify register, serving
// 512-byte sectors from a backing disk file. The driver busy-polls the used
// ring, so no interrupt is needed.
class VirtioBlk final : public PciDevice, public MmioDevice {
public:
    static constexpr std::uint16_t PciVendorId = 0x1af4;
    static constexpr std::uint16_t PciDeviceId = 0x1042;
    static constexpr std::uint64_t BarBase = 0xc0000000;
    static constexpr std::uint64_t BarSize = 0x4000;

    VirtioBlk(std::string_view diskPath, std::span<std::uint8_t> guestRam);

    [[nodiscard]] std::uint32_t configRead(std::uint16_t offset, std::uint8_t size) override;
    void configWrite(std::uint16_t offset, std::uint8_t size, std::uint32_t value) override;

    [[nodiscard]] std::uint64_t mmioRead(std::uint64_t offset, std::uint8_t size) override;
    void mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) override;

private:
    static constexpr std::uint16_t QueueSize = 16;

    [[nodiscard]] std::uint64_t commonRead(std::uint64_t offset, std::uint8_t size) const;
    void commonWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value);
    void processQueue();
    void readSectors(std::uint64_t sector, std::uint64_t guestAddress, std::uint32_t length);
    void writeSectors(std::uint64_t sector, std::uint64_t guestAddress, std::uint32_t length);

    template<typename T>
    [[nodiscard]] T ramRead(std::uint64_t address) const;
    template<typename T>
    void ramWrite(std::uint64_t address, T value);

    std::span<std::uint8_t> m_guestRam;
    std::fstream m_disk;
    std::uint64_t m_capacitySectors { 0 };

    std::array<std::uint8_t, 256> m_config {};
    std::uint32_t m_bar0 { 0 };
    std::uint32_t m_bar1 { 0 };

    std::uint32_t m_deviceFeatureSelect { 0 };
    std::uint32_t m_driverFeatureSelect { 0 };
    std::uint64_t m_driverFeatures { 0 };
    std::uint8_t m_deviceStatus { 0 };
    std::uint16_t m_queueSelect { 0 };
    std::uint16_t m_queueSizeReg { QueueSize };
    std::uint16_t m_queueEnable { 0 };
    std::uint64_t m_queueDesc { 0 };
    std::uint64_t m_queueAvail { 0 };
    std::uint64_t m_queueUsed { 0 };
    std::uint16_t m_lastAvailIdx { 0 };
};

} // namespace tinyvmm
