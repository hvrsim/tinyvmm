#pragma once

#include "devices/virtio/VirtioPciDevice.h"
#include "platform/NetworkBackend.h"
#include "platform/VhostNet.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace tinyvmm {

// Modern virtio-net with a queue pair per guest CPU. Each pair (receiveq_i /
// transmitq_i) is bound to its own multiqueue-TAP queue and serviced by its own
// RX thread. Frames move with zero copies: transmit gathers the guest's readable
// descriptors straight into a writev(), and receive scatters a readv() straight
// into the guest's writable descriptors. The control queue negotiates the active
// pair count (VIRTIO_NET_F_MQ).
class VirtioNet final : public VirtioPciDevice {
public:
    static constexpr std::uint16_t VirtioDeviceId = 1;
    static constexpr std::uint16_t PciDeviceId = 0x1041;
    static constexpr std::uint16_t QueueSize = 1024;
    static constexpr std::uint16_t MaxQueuePairs = 32;
    static constexpr std::array<std::uint8_t, 6> DefaultMac { 0x02, 0x54, 0x00, 0x12, 0x34, 0x56 };

    VirtioNet(std::vector<std::unique_ptr<NetworkBackend>> backends, std::uint16_t queuePairs,
        std::span<std::uint8_t> guestRam, MsiController* msi, EventController* events,
        bool vhostOffload, std::array<std::uint8_t, 6> mac = DefaultMac);
    ~VirtioNet() override;

    VirtioNet(const VirtioNet&) = delete;
    VirtioNet& operator=(const VirtioNet&) = delete;

private:
    // One receive/transmit queue pair: its TAP queue and the synchronisation used
    // to wake its RX thread. receiveq_i is virtqueue 2*i, transmitq_i is 2*i + 1.
    struct QueuePair {
        std::unique_ptr<NetworkBackend> backend;
        std::mutex mutex;
        std::condition_variable bufferPosted; // Signalled when the guest posts RX buffers.
        std::thread receiveThread;
        std::vector<NetSegment> txSegments; // Reused gather list (held under the TX queue lock).
        std::atomic_bool vhostActive { false };
        std::atomic_bool vhostUnavailable { false };
        bool backendActive { true };
    };

    [[nodiscard]] std::uint16_t receiveQueueIndex(std::uint16_t pair) const { return static_cast<std::uint16_t>(2 * pair); }
    [[nodiscard]] std::uint16_t transmitQueueIndex(std::uint16_t pair) const { return static_cast<std::uint16_t>(2 * pair + 1); }
    [[nodiscard]] bool multiqueueNegotiated() const;
    [[nodiscard]] std::uint16_t effectiveQueuePairs() const;
    [[nodiscard]] std::uint16_t controlQueueIndex() const;

    [[nodiscard]] std::uint64_t deviceConfigRead(std::uint64_t offset, std::uint8_t size) const override;
    void deviceConfigWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) override;
    void resetDevice() override;
    void resetQueue(std::uint16_t queueIndex) override;
    void beforeQueueKick(std::uint16_t queueIndex) override;
    [[nodiscard]] bool queueKickOffloaded(std::uint16_t queueIndex) const override;
    void processQueue(std::uint16_t queueIndex, VirtQueue& queue) override;

    void receiveLoop(std::uint16_t pair);
    void startReceiveLoop(std::uint16_t pair);
    void stopReceiveLoops();
    void dropVhostOffload();
    void processTransmitQueue(std::uint16_t pair, VirtQueue& queue);
    void processControlQueue(VirtQueue& queue);
    void setActiveQueuePairs(std::uint16_t pairs);
    void tryStartVhost(std::uint16_t pair);
    void stopVhost(std::uint16_t pair);

    void buildWritableSegments(const VirtQueueRequest& request, std::vector<NetSegment>& segments) const;
    [[nodiscard]] std::size_t copyFrameToGuest(const VirtQueueRequest& request, std::span<const std::uint8_t> frame, std::vector<std::uint8_t>& scratch) const;
    [[nodiscard]] bool transmitFrame(std::uint16_t pair, VirtQueue& queue, const VirtQueueRequest& request);
    [[nodiscard]] bool handleControlCommand(VirtQueue& queue, const VirtQueueRequest& request);

    [[nodiscard]] std::uint16_t backendHeaderSize() const;
    [[nodiscard]] std::uint16_t virtioHeaderSize() const;
    [[nodiscard]] bool mergeableRxBuffers() const;
    [[nodiscard]] bool appendReadableBytes(VirtQueue& queue, const VirtQueueRequest& request, std::size_t skipBytes, std::size_t maxBytes, std::vector<std::uint8_t>& bytes);

    std::vector<std::unique_ptr<QueuePair>> m_pairs;
    std::vector<std::unique_ptr<VhostNetAccelerator>> m_vhost;
    EventController* m_events { nullptr };
    bool m_vhostOffload { true };
    std::uint16_t m_queuePairs { 1 };
    std::uint16_t m_backendHeaderSize { 12 }; // Cached; the backend's header size is constant.
    std::array<std::uint8_t, 6> m_mac;
    mutable std::mutex m_stateMutex; // Guards m_mac and m_activePairs.
    std::uint16_t m_activePairs { 1 };
    std::atomic_bool m_stopReceiveThreads { false };
    std::atomic_uint64_t m_rxDropped { 0 };
    std::atomic_uint64_t m_txDropped { 0 };
};

} // namespace tinyvmm
