#pragma once

#include "devices/console/ConsoleOutput.h"
#include "devices/virtio/VirtioPciDevice.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>
#include <thread>

namespace tinyvmm {

// Modern virtio-pci console. Queue 1 carries guest-to-host transmit buffers and
// queue 0 carries host-to-guest input when the selected host target is readable.
class VirtioConsole final : public VirtioPciDevice {
public:
    static constexpr std::uint16_t VirtioDeviceId = 3;
    static constexpr std::uint16_t PciDeviceId = 0x1043;
    static constexpr std::uint16_t QueueSize = 256;

    VirtioConsole(ConsoleOutput& output, std::span<std::uint8_t> guestRam, MsiController* msi);
    ~VirtioConsole() override;

private:
    enum class QueueIndex : std::uint16_t {
        ReceiveQueue = 0,
        TransmitQueue = 1,
    };

    [[nodiscard]] std::uint64_t deviceConfigRead(std::uint64_t offset, std::uint8_t size) const override;
    void resetDevice() override;
    void processQueue(std::uint16_t queueIndex, VirtQueue& queue) override;
    void processReceiveQueue(VirtQueue& queue);
    void processTransmitQueue(VirtQueue& queue);
    [[nodiscard]] bool flushReceiveQueue();
    void writeDescriptor(const VirtQueueDescriptor& descriptor, VirtQueue& queue);
    void inputLoop();

    ConsoleOutput& m_output;
    std::deque<VirtQueueRequest> m_receiveRequests;
    std::deque<std::uint8_t> m_pendingInput;
    std::mutex m_mutex;
    std::thread m_inputThread;
    std::atomic_bool m_stopInput { false };
};

} // namespace tinyvmm
