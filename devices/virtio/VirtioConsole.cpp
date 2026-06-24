#include "devices/virtio/VirtioConsole.h"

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

VirtioConsole::VirtioConsole(ConsoleOutput& output, std::span<std::uint8_t> guestRam, MsiController* msi)
    : VirtioPciDevice(virtioConsoleConfig(), guestRam, msi)
    , m_output(output)
{
}

std::uint64_t VirtioConsole::deviceConfigRead(std::uint64_t, std::uint8_t) const
{
    return 0;
}

void VirtioConsole::processQueue(std::uint16_t queueIndex, VirtQueue& queue)
{
    if (static_cast<QueueIndex>(queueIndex) == QueueIndex::TransmitQueue)
        processTransmitQueue(queue);
}

void VirtioConsole::processTransmitQueue(VirtQueue& queue)
{
    while (std::optional<VirtQueueRequest> request = queue.popAvailable()) {
        for (const VirtQueueDescriptor& descriptor : request->descriptors)
            writeDescriptor(descriptor, queue);
        queue.pushUsed(request->head, 0);
    }
}

void VirtioConsole::writeDescriptor(const VirtQueueDescriptor& descriptor, VirtQueue& queue)
{
    if (descriptor.isWritable())
        return;

    std::span<const std::uint8_t> bytes = queue.readableBytes(descriptor.address, descriptor.length);
    if (!bytes.empty())
        m_output.write(bytes);
}

} // namespace tinyvmm
