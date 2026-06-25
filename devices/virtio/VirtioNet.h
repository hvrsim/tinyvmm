#pragma once

#include "core/NetworkBackend.h"
#include "devices/virtio/VirtioPciDevice.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace tinyvmm {

class VirtioNet final : public VirtioPciDevice {
public:
    static constexpr std::uint16_t VirtioDeviceId = 1;
    static constexpr std::uint16_t PciDeviceId = 0x1041;
    static constexpr std::uint16_t QueueSize = 1024;
    static constexpr std::array<std::uint8_t, 6> DefaultMac { 0x02, 0x54, 0x00, 0x12, 0x34, 0x56 };

    VirtioNet(std::unique_ptr<NetworkBackend> backend, std::span<std::uint8_t> guestRam, MsiController* msi,
        std::array<std::uint8_t, 6> mac = DefaultMac);
    ~VirtioNet() override;

    VirtioNet(const VirtioNet&) = delete;
    VirtioNet& operator=(const VirtioNet&) = delete;

private:
    enum class QueueIndex : std::uint16_t {
        Receive = 0,
        Transmit = 1,
        Control = 2,
    };

    [[nodiscard]] std::uint64_t deviceConfigRead(std::uint64_t offset, std::uint8_t size) const override;
    void deviceConfigWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) override;
    void resetDevice() override;
    void resetQueue(std::uint16_t queueIndex) override;
    void processQueue(std::uint16_t queueIndex, VirtQueue& queue) override;

    void receiveLoop();
    void stopReceiveLoop();
    void processReceiveQueue(VirtQueue& queue);
    void processTransmitQueue(VirtQueue& queue);
    void processControlQueue(VirtQueue& queue);
    void flushReceiveQueue();

    [[nodiscard]] bool transmitFrame(VirtQueue& queue, const VirtQueueRequest& request);
    [[nodiscard]] std::uint32_t receiveFrame(VirtQueue& queue, const VirtQueueRequest& request, std::span<const std::uint8_t> frame);
    [[nodiscard]] bool handleControlCommand(VirtQueue& queue, const VirtQueueRequest& request);

    [[nodiscard]] std::uint16_t virtioHeaderSize() const;
    [[nodiscard]] bool mergeableRxBuffers() const;
    [[nodiscard]] std::size_t writableBytes(const VirtQueueRequest& request) const;
    [[nodiscard]] bool copyToWritableDescriptors(VirtQueue& queue, const VirtQueueRequest& request, std::span<const std::uint8_t> bytes);
    [[nodiscard]] bool appendReadableBytes(VirtQueue& queue, const VirtQueueRequest& request, std::size_t skipBytes, std::size_t maxBytes, std::vector<std::uint8_t>& bytes);

    std::unique_ptr<NetworkBackend> m_backend;
    std::array<std::uint8_t, 6> m_mac;
    std::deque<VirtQueueRequest> m_receiveRequests;
    std::deque<std::vector<std::uint8_t>> m_pendingFrames;
    mutable std::mutex m_mutex;
    std::thread m_receiveThread;
    std::atomic_bool m_stopReceiveThread { false };
    std::uint64_t m_rxDropped { 0 };
    std::uint64_t m_txDropped { 0 };
};

} // namespace tinyvmm
