#include "devices/virtio/VirtQueue.h"

#include <algorithm>
#include <atomic>

namespace tinyvmm {

namespace {

    constexpr std::uint16_t VirtqDescFlagNext = 1;
    constexpr std::uint16_t VirtqDescFlagWrite = 2;

} // namespace

bool VirtQueueDescriptor::hasNext() const
{
    return (flags & VirtqDescFlagNext) != 0;
}

bool VirtQueueDescriptor::isWritable() const
{
    return (flags & VirtqDescFlagWrite) != 0;
}

VirtQueue::VirtQueue(std::span<std::uint8_t> guestRam, std::uint16_t size)
    : m_guestRam(guestRam)
    , m_size(size)
    , m_maxSize(size)
{
}

void VirtQueue::reset()
{
    m_size = m_maxSize;
    m_enabled = false;
    m_descriptorTable = 0;
    m_availableRing = 0;
    m_usedRing = 0;
    m_lastAvailableIndex = 0;
}

void VirtQueue::setSize(std::uint16_t size)
{
    if (size == 0 || size > m_maxSize)
        return;
    m_size = size;
}

void VirtQueue::setEnabled(bool enabled)
{
    m_enabled = enabled;
    if (!enabled)
        m_lastAvailableIndex = 0;
}

void VirtQueue::setDescriptorTable(std::uint64_t address)
{
    m_descriptorTable = address;
}

void VirtQueue::setAvailableRing(std::uint64_t address)
{
    m_availableRing = address;
}

void VirtQueue::setUsedRing(std::uint64_t address)
{
    m_usedRing = address;
}

std::optional<VirtQueueRequest> VirtQueue::popAvailable()
{
    if (!m_enabled || m_size == 0 || m_descriptorTable == 0 || m_availableRing == 0 || m_usedRing == 0)
        return std::nullopt;

    std::atomic_thread_fence(std::memory_order_acquire);
    const std::uint16_t availableIndex = readObject<std::uint16_t>(m_availableRing + 2);
    if (m_lastAvailableIndex == availableIndex)
        return std::nullopt;

    const std::uint16_t ringSlot = static_cast<std::uint16_t>(m_lastAvailableIndex % m_size);
    const std::uint16_t head = readObject<std::uint16_t>(m_availableRing + 4 + static_cast<std::uint64_t>(ringSlot) * 2);
    ++m_lastAvailableIndex;

    if (head >= m_size)
        return std::nullopt;

    VirtQueueRequest request;
    request.head = head;
    request.descriptors.reserve(m_size);

    std::uint16_t index = head;
    for (std::uint16_t guard = 0; guard < m_size; ++guard) {
        if (index >= m_size)
            return std::nullopt;

        VirtQueueDescriptor descriptor = readDescriptor(index);
        request.descriptors.push_back(descriptor);
        if (!descriptor.hasNext())
            return request;
        index = descriptor.next;
    }

    return std::nullopt;
}

void VirtQueue::pushUsed(std::uint16_t head, std::uint32_t length)
{
    if (!m_enabled || m_size == 0 || m_usedRing == 0)
        return;

    const std::uint16_t usedIndex = readObject<std::uint16_t>(m_usedRing + 2);
    const std::uint16_t usedSlot = static_cast<std::uint16_t>(usedIndex % m_size);
    const std::uint64_t usedElement = m_usedRing + 4 + static_cast<std::uint64_t>(usedSlot) * 8;
    writeObject<std::uint32_t>(usedElement, head);
    writeObject<std::uint32_t>(usedElement + 4, length);
    std::atomic_thread_fence(std::memory_order_release);
    writeObject<std::uint16_t>(m_usedRing + 2, static_cast<std::uint16_t>(usedIndex + 1));
}

bool VirtQueue::read(std::uint64_t address, std::span<std::uint8_t> destination) const
{
    if (!contains(address, destination.size()))
        return false;

    std::memcpy(destination.data(), m_guestRam.data() + address, destination.size());
    return true;
}

bool VirtQueue::write(std::uint64_t address, std::span<const std::uint8_t> source)
{
    if (!contains(address, source.size()))
        return false;

    std::memcpy(m_guestRam.data() + address, source.data(), source.size());
    return true;
}

std::span<const std::uint8_t> VirtQueue::readableBytes(std::uint64_t address, std::uint32_t length) const
{
    if (!contains(address, length))
        return {};
    return { m_guestRam.data() + address, length };
}

std::span<std::uint8_t> VirtQueue::writableBytes(std::uint64_t address, std::uint32_t length)
{
    if (!contains(address, length))
        return {};
    return { m_guestRam.data() + address, length };
}

bool VirtQueue::contains(std::uint64_t address, std::uint64_t length) const
{
    return address <= m_guestRam.size() && length <= m_guestRam.size() - address;
}

VirtQueueDescriptor VirtQueue::readDescriptor(std::uint16_t index) const
{
    const std::uint64_t base = m_descriptorTable + static_cast<std::uint64_t>(index) * 16;
    return {
        readObject<std::uint64_t>(base),
        readObject<std::uint32_t>(base + 8),
        readObject<std::uint16_t>(base + 12),
        readObject<std::uint16_t>(base + 14),
    };
}

} // namespace tinyvmm
