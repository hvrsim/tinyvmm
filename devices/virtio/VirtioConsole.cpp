#include "devices/virtio/VirtioConsole.h"

#include <algorithm>
#include <span>

namespace tinyvmm {

namespace {

    VirtioPciDeviceConfig virtioConsoleConfig()
    {
        return {
            .virtioDeviceId = VirtioConsole::VirtioDeviceId,
            .classCode = 0x07, // Communication controller.
            .subclass = 0x80, // Other communication device.
            .programmingInterface = 0x00,
            .queueCount = 2,
            .queueSize = VirtioConsole::QueueSize,
            .deviceFeatures = 0,
            .deviceConfigSize = 0x1000,
        };
    }

} // namespace

VirtioConsole::VirtioConsole(std::span<std::uint8_t> guestRam, MsiController* msi)
    : VirtioPciDevice(virtioConsoleConfig(), guestRam, msi)
    , Console(true)
{
}

VirtioConsole::~VirtioConsole() = default;

std::uint64_t VirtioConsole::deviceConfigRead(std::uint64_t, std::uint8_t) const
{
    return 0;
}

void VirtioConsole::processQueue(std::uint16_t queueIndex, VirtQueue& queue)
{
    bool deliveredInput = false;
    {
        std::lock_guard lock(m_mutex);
        if (static_cast<QueueIndex>(queueIndex) == QueueIndex::ReceiveQueue) {
            processReceiveQueue(queue);
            deliveredInput = flushReceiveQueue();
        } else if (static_cast<QueueIndex>(queueIndex) == QueueIndex::TransmitQueue)
            processTransmitQueue(queue);
    }

    if (deliveredInput)
        raiseQueueInterrupt(queueIndex);
}

void VirtioConsole::resetDevice()
{
    std::lock_guard lock(m_mutex);
    m_receiveRequests.clear();
    m_pendingInput.clear();
}

void VirtioConsole::processReceiveQueue(VirtQueue& queue)
{
    while (std::optional<VirtQueueRequest> request = queue.popAvailable())
        m_receiveRequests.push_back(std::move(*request));
}

void VirtioConsole::processTransmitQueue(VirtQueue& queue)
{
    while (std::optional<VirtQueueRequest> request = queue.popAvailable()) {
        for (const VirtQueueDescriptor& descriptor : request->descriptors)
            writeDescriptor(descriptor, queue);
        queue.pushUsed(request->head, 0);
    }
}

bool VirtioConsole::flushReceiveQueue()
{
    bool delivered = false;
    VirtQueue& receiveQueue = queue(static_cast<std::uint16_t>(QueueIndex::ReceiveQueue));

    while (!m_pendingInput.empty() && !m_receiveRequests.empty()) {
        VirtQueueRequest request = std::move(m_receiveRequests.front());
        m_receiveRequests.pop_front();

        std::uint32_t usedLength = 0;
        for (const VirtQueueDescriptor& descriptor : request.descriptors) {
            if (!descriptor.isWritable())
                continue;

            std::span<std::uint8_t> bytes = receiveQueue.writableBytes(descriptor.address, descriptor.length);
            if (bytes.empty())
                continue;

            const std::size_t count = std::min(bytes.size(), m_pendingInput.size());
            for (std::size_t i = 0; i < count; ++i) {
                bytes[i] = m_pendingInput.front();
                m_pendingInput.pop_front();
            }
            usedLength += static_cast<std::uint32_t>(count);
            if (m_pendingInput.empty())
                break;
        }

        receiveQueue.pushUsed(request.head, usedLength);
        delivered = true;
    }

    return delivered;
}

void VirtioConsole::writeDescriptor(const VirtQueueDescriptor& descriptor, VirtQueue& queue)
{
    if (descriptor.isWritable())
        return;

    std::span<const std::uint8_t> bytes = queue.readableBytes(descriptor.address, descriptor.length);
    if (!bytes.empty())
        write(bytes);
}

// Host input from the core console loop. Runs on the ConsoleHost thread, so the
// pending-input buffer and receive virtqueue are guarded by m_mutex against the
// vCPU thread. Any newly satisfied receive buffers raise the queue interrupt.
void VirtioConsole::receive(std::span<const std::uint8_t> bytes)
{
    bool deliveredInput = false;
    {
        std::lock_guard lock(m_mutex);
        m_pendingInput.insert(m_pendingInput.end(), bytes.begin(), bytes.end());
        deliveredInput = flushReceiveQueue();
    }

    if (deliveredInput)
        raiseQueueInterrupt(static_cast<std::uint16_t>(QueueIndex::ReceiveQueue));
}

} // namespace tinyvmm
