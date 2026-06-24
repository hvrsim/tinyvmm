#pragma once

#include "devices/console/ConsoleOutput.h"
#include "devices/virtio/VirtioPciDevice.h"

#include <cstdint>
#include <span>

namespace tinyvmm {

// Modern virtio-pci console. Queue 1 carries guest-to-host transmit buffers; the
// receive queue is accepted but left empty because tinyvmm exposes output-only
// host consoles today.
class VirtioConsole final : public VirtioPciDevice {
public:
    static constexpr std::uint16_t VirtioDeviceId = 3;
    static constexpr std::uint16_t PciDeviceId = 0x1043;
    static constexpr std::uint16_t QueueSize = 256;

    VirtioConsole(ConsoleOutput& output, std::span<std::uint8_t> guestRam, MsiController* msi);

private:
    enum class QueueIndex : std::uint16_t {
        ReceiveQueue = 0,
        TransmitQueue = 1,
    };

    [[nodiscard]] std::uint64_t deviceConfigRead(std::uint64_t offset, std::uint8_t size) const override;
    void processQueue(std::uint16_t queueIndex, VirtQueue& queue) override;
    void processTransmitQueue(VirtQueue& queue);
    void writeDescriptor(const VirtQueueDescriptor& descriptor, VirtQueue& queue);

    ConsoleOutput& m_output;
};

} // namespace tinyvmm
