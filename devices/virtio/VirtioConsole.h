#pragma once

#include "core/Console.h"
#include "devices/virtio/VirtioPciDevice.h"

#include <cstdint>
#include <deque>
#include <mutex>
#include <span>

namespace tinyvmm {

// Modern virtio-pci console. Queue 1 carries guest-to-host transmit buffers and
// queue 0 carries host-to-guest input, delivered through the Console base's
// receive() callback (driven by the core ConsoleHost loop).
class VirtioConsole final : public VirtioPciDevice, public Console {
public:
    static constexpr std::uint16_t VirtioDeviceId = 3;
    static constexpr std::uint16_t PciDeviceId = 0x1043;
    static constexpr std::uint16_t QueueSize = 256;

    VirtioConsole(std::span<std::uint8_t> guestRam, MsiController* msi);
    ~VirtioConsole() override;

private:
    enum class QueueIndex : std::uint16_t {
        ReceiveQueue = 0,
        TransmitQueue = 1,
    };

    [[nodiscard]] std::uint64_t deviceConfigRead(std::uint64_t offset, std::uint8_t size) const override;
    void resetDevice() override;
    void processQueue(std::uint16_t queueIndex, VirtQueue& queue) override;
    void receive(std::span<const std::uint8_t> bytes) override;
    void processReceiveQueue(VirtQueue& queue);
    void processTransmitQueue(VirtQueue& queue);
    [[nodiscard]] bool flushReceiveQueue();
    void writeDescriptor(const VirtQueueDescriptor& descriptor, VirtQueue& queue);

    std::deque<VirtQueueRequest> m_receiveRequests;
    std::deque<std::uint8_t> m_pendingInput;
    std::mutex m_mutex;
};

} // namespace tinyvmm
