#pragma once

#include "devices/virtio/VirtioPciDevice.h"

#include <cstdint>
#include <fstream>
#include <span>
#include <string_view>

namespace tinyvmm {

// Modern virtio-pci block device. The PCI config space, BAR layout, common
// config, notifications, and split virtqueue mechanics are provided by
// VirtioPciDevice; this class only implements the block device configuration and
// request semantics for a raw disk image.
class VirtioBlk final : public VirtioPciDevice {
public:
    static constexpr std::uint16_t VirtioDeviceId = 2;
    static constexpr std::uint16_t PciDeviceId = 0x1042;
    static constexpr std::uint16_t QueueSize = 256;

    VirtioBlk(std::string_view diskPath, bool readOnly, std::span<std::uint8_t> guestRam, MsiController* msi);

private:
    [[nodiscard]] std::uint64_t deviceConfigRead(std::uint64_t offset, std::uint8_t size) const override;
    void processQueue(std::uint16_t queueIndex, VirtQueue& queue) override;

    [[nodiscard]] std::uint32_t processRequest(VirtQueue& queue, const VirtQueueRequest& request);
    [[nodiscard]] bool readSectors(VirtQueue& queue, std::uint64_t sector, const VirtQueueDescriptor& descriptor);
    [[nodiscard]] bool writeSectors(VirtQueue& queue, std::uint64_t sector, const VirtQueueDescriptor& descriptor);

    std::fstream m_disk;
    std::uint64_t m_capacitySectors { 0 };
    bool m_readOnly { false };
};

} // namespace tinyvmm
