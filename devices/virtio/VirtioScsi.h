#pragma once

#include "core/block/BlockPool.h"
#include "devices/virtio/VirtioPciDevice.h"
#include "platform/BlockDevice.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace tinyvmm {

class BlockPool;

// A modern virtio-scsi HBA exposing a single SCSI target (channel 0, target 0,
// LUN 0) backed by a BlockDevice. The control and event queues plus one request
// queue per guest CPU are provided by VirtioPciDevice; data-bearing SCSI commands
// are dispatched to the shared BlockPool so disk I/O runs off the vCPU threads and
// across all cores at once. Raw images are read/write direct-access disks; ISO
// images are presented read-only with 2048-byte logical blocks.
class VirtioScsi final : public VirtioPciDevice {
public:
    static constexpr std::uint16_t VirtioDeviceId = 8; // VIRTIO_ID_SCSI.
    static constexpr std::uint16_t PciDeviceId = 0x1048;
    static constexpr std::uint16_t QueueSize = 256;

    VirtioScsi(std::unique_ptr<BlockDevice> device, BlockPool& pool, std::uint16_t requestQueues,
        bool cdrom, std::span<std::uint8_t> guestRam, MsiController* msi, EventController* events = nullptr);

private:
    // virtio-scsi virtqueue layout: controlq, eventq, then the request queues.
    static constexpr std::uint16_t ControlQueue = 0;
    static constexpr std::uint16_t EventQueue = 1;
    static constexpr std::uint16_t FirstRequestQueue = 2;

    static constexpr std::uint32_t CdbSize = 32;
    static constexpr std::uint32_t SenseSize = 96;
    static constexpr std::uint32_t RequestHeaderSize = 8 + 8 + 1 + 1 + 1 + CdbSize; // 51.
    static constexpr std::uint32_t ResponseHeaderSize = 4 + 4 + 2 + 1 + 1 + SenseSize; // 108.

    // A SCSI request whose data transfer is being serviced asynchronously by the
    // BlockPool. The completion finalises the response in the writable buffers and
    // A SCSI request whose data transfer is being serviced asynchronously by the
    // BlockPool. The completion finalises the response in the writable buffers and
    // publishes it to the used ring. Only the ring identifiers are kept (not the
    // descriptor list), so the popped request can be reused without allocating.
    struct PendingRequest {
        std::uint16_t queueIndex { 0 };
        std::uint16_t head { 0 };
        std::uint16_t ringDescriptors { 1 };
        std::vector<BlockSegment> writable; // Full device-writable stream (response header + data-in).
        std::uint32_t dataInLength { 0 }; // Bytes the pool transfers into data-in (reads) or 0.
        std::uint32_t dataInCapacity { 0 };
    };

    [[nodiscard]] std::uint64_t deviceConfigRead(std::uint64_t offset, std::uint8_t size) const override;
    void resetDevice() override;
    void processQueue(std::uint16_t queueIndex, VirtQueue& queue) override;

    void processControlQueue(std::uint16_t queueIndex, VirtQueue& queue);
    void processRequestQueue(std::uint16_t queueIndex, VirtQueue& queue);

    // Returns true if the request was dispatched asynchronously (its used entry
    // will be published by the completion), false if it was completed inline.
    [[nodiscard]] bool handleRequest(std::uint16_t queueIndex, VirtQueue& queue, const VirtQueueRequest& request);
    [[nodiscard]] bool submitIo(std::uint16_t queueIndex, const VirtQueueRequest& request,
        std::span<const BlockSegment> writable, std::vector<BlockSegment> ioSegments,
        BlockOpType type, std::uint64_t offset, std::uint32_t dataInLength, std::uint32_t dataInCapacity);
    void finishIo(PendingRequest& pending, bool success);

    // SCSI command interpreter for non-data commands. Fills dataIn and returns the
    // SCSI status byte (and sense on CHECK CONDITION).
    [[nodiscard]] std::uint8_t executeCommand(std::span<const std::uint8_t> cdb,
        std::vector<std::uint8_t>& dataIn, std::array<std::uint8_t, 18>& sense) const;

    void completeInline(VirtQueue& queue, const VirtQueueRequest& request, std::span<const BlockSegment> writable,
        std::uint8_t status, std::span<const std::uint8_t> sense, std::span<const std::uint8_t> dataIn,
        std::uint32_t dataInCapacity);

    std::unique_ptr<BlockDevice> m_device;
    BlockPool& m_pool;
    std::uint16_t m_requestQueues { 1 };
    bool m_cdrom { false };
};

} // namespace tinyvmm
