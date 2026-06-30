#include "devices/virtio/VirtQueue.h"

#include "devices/virtio/VirtioFeatures.h"

#include <atomic>

namespace tinyvmm {

namespace {

    constexpr std::size_t SplitDescriptorSize = 16;
    constexpr std::size_t PackedDescriptorSize = 16;
    constexpr std::size_t UsedElementSize = 8;
    constexpr std::size_t MaxIndirectEntries = 4096;

    // Event-index edge test (virtio 1.2, 2.7.10): true when new_idx has just
    // crossed event_idx since old, accounting for 16-bit wraparound.
    [[nodiscard]] bool vringNeedEvent(std::uint16_t event, std::uint16_t newIndex, std::uint16_t old)
    {
        return static_cast<std::uint16_t>(newIndex - event - 1) < static_cast<std::uint16_t>(newIndex - old);
    }

} // namespace

VirtQueue::VirtQueue(std::span<std::uint8_t> guestRam, std::uint16_t size)
    : m_guestRam(guestRam)
    , m_size(size)
    , m_maxSize(size)
{
}

void VirtQueue::configure(std::uint64_t driverFeatures)
{
    m_packed = (driverFeatures & VirtioFeature::RingPacked) != 0;
    m_indirect = (driverFeatures & VirtioFeature::IndirectDesc) != 0;
    m_eventIdx = (driverFeatures & VirtioFeature::EventIdx) != 0;
    m_inOrder = (driverFeatures & VirtioFeature::InOrder) != 0;
}

void VirtQueue::reset()
{
    m_size = m_maxSize;
    m_enabled = false;
    m_descriptorArea = 0;
    m_driverArea = 0;
    m_deviceArea = 0;
    m_packed = false;
    m_indirect = false;
    m_eventIdx = false;
    m_inOrder = false;
    m_lastAvailableIndex = 0;
    m_usedIndex = 0;
    m_availPosition = 0;
    m_usedPosition = 0;
    m_availWrap = true;
    m_usedWrap = true;
    m_signalledUsed = 0;
    m_signalledUsedValid = false;
    m_lastSignalledUsedIndex = 0;
    m_lastSignalledWrap = true;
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
    if (!enabled) {
        m_lastAvailableIndex = 0;
        m_usedIndex = 0;
        m_availPosition = 0;
        m_usedPosition = 0;
        m_availWrap = true;
        m_usedWrap = true;
        m_signalledUsed = 0;
        m_signalledUsedValid = false;
        m_lastSignalledUsedIndex = 0;
        m_lastSignalledWrap = true;
        return;
    }

    if (ready())
        primeDriverNotifications();
}

void VirtQueue::setDescriptorArea(std::uint64_t address)
{
    m_descriptorArea = address;
}

void VirtQueue::setDriverArea(std::uint64_t address)
{
    m_driverArea = address;
}

void VirtQueue::setDeviceArea(std::uint64_t address)
{
    m_deviceArea = address;
}

bool VirtQueue::ready() const
{
    return m_enabled && m_size != 0 && m_descriptorArea != 0 && m_driverArea != 0 && m_deviceArea != 0;
}

bool VirtQueue::popAvailable(VirtQueueRequest& request)
{
    if (!ready())
        return false;
    return m_packed ? popPacked(request) : popSplit(request);
}

void VirtQueue::pushUsed(const VirtQueueRequest& request, std::uint32_t length)
{
    if (!ready())
        return;
    if (m_packed)
        pushUsedPacked(request, length);
    else
        pushUsedSplit(request, length);
}

bool VirtQueue::shouldInterrupt()
{
    if (!ready())
        return false;
    return m_packed ? shouldInterruptPacked() : shouldInterruptSplit();
}

// Re-arms driver notifications so the guest keeps kicking us: for split with
// EVENT_IDX this publishes avail_event = next expected index; otherwise it clears
// the device-side suppression (split used flags / packed device event area).
void VirtQueue::primeDriverNotifications()
{
    if (m_packed) {
        writeObject<std::uint16_t>(m_deviceArea + 0, 0);
        writeObject<std::uint16_t>(m_deviceArea + 2, VirtqPackedEvent::Enable);
        return;
    }

    if (m_eventIdx) {
        const std::uint64_t availEvent = m_deviceArea + 4 + static_cast<std::uint64_t>(m_size) * UsedElementSize;
        writeObject<std::uint16_t>(availEvent, m_lastAvailableIndex);
    } else {
        writeObject<std::uint16_t>(m_deviceArea + 0, 0); // Clear VRING_USED_F_NO_NOTIFY.
    }
}

bool VirtQueue::expandIndirect(const VirtQueueDescriptor& indirect, std::vector<VirtQueueDescriptor>& out) const
{
    if (indirect.length == 0 || (indirect.length % SplitDescriptorSize) != 0)
        return false;

    const std::uint32_t count = indirect.length / SplitDescriptorSize;
    if (count > MaxIndirectEntries || !contains(indirect.address, indirect.length))
        return false;

    if (m_packed) {
        // Packed indirect tables are a flat array consumed in order; NEXT is not
        // used and the id field is ignored (the ring descriptor carries the id).
        // Note the packed layout puts flags at offset 14 (id is at 12), unlike the
        // split layout descriptorAt() decodes, so read the fields directly here.
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint8_t* source = m_guestRam.data() + indirect.address + static_cast<std::uint64_t>(i) * PackedDescriptorSize;
            std::uint64_t address = 0;
            std::uint32_t length = 0;
            std::uint16_t flags = 0;
            std::memcpy(&address, source, 8);
            std::memcpy(&length, source + 8, 4);
            std::memcpy(&flags, source + 14, 2);
            out.push_back({ address, length, static_cast<std::uint16_t>(flags & VirtqDescFlag::Write), 0 });
        }
        return true;
    }

    // Split indirect tables are chained through the next field from entry 0.
    std::uint32_t index = 0;
    for (std::uint32_t guard = 0; guard < count; ++guard) {
        if (index >= count)
            return false;
        const VirtQueueDescriptor descriptor = descriptorAt(indirect.address + static_cast<std::uint64_t>(index) * SplitDescriptorSize);
        out.push_back({ descriptor.address,
            descriptor.length,
            static_cast<std::uint16_t>(descriptor.flags & VirtqDescFlag::Write),
            0 });
        if (!descriptor.hasNext())
            return true;
        index = descriptor.next;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Split ring
// ---------------------------------------------------------------------------

VirtQueueDescriptor VirtQueue::descriptorAt(std::uint64_t base) const
{
    // The caller has already proven base..base+16 lies within guest RAM, so this
    // skips the per-field bounds checks readObject would otherwise repeat.
    VirtQueueDescriptor descriptor {};
    const std::uint8_t* source = m_guestRam.data() + base;
    std::memcpy(&descriptor.address, source, 8);
    std::memcpy(&descriptor.length, source + 8, 4);
    std::memcpy(&descriptor.flags, source + 12, 2);
    std::memcpy(&descriptor.next, source + 14, 2);
    return descriptor;
}

VirtQueueDescriptor VirtQueue::readSplitDescriptor(std::uint64_t tableBase, std::uint16_t index) const
{
    const std::uint64_t base = tableBase + static_cast<std::uint64_t>(index) * SplitDescriptorSize;
    return {
        readObject<std::uint64_t>(base),
        readObject<std::uint32_t>(base + 8),
        readObject<std::uint16_t>(base + 12),
        readObject<std::uint16_t>(base + 14),
    };
}

bool VirtQueue::popSplit(VirtQueueRequest& request)
{
    std::atomic_thread_fence(std::memory_order_acquire);
    const std::uint16_t availableIndex = readObject<std::uint16_t>(m_driverArea + 2);
    if (m_lastAvailableIndex == availableIndex) {
        primeDriverNotifications();
        return false;
    }

    const std::uint16_t ringSlot = static_cast<std::uint16_t>(m_lastAvailableIndex % m_size);
    const std::uint16_t head = readObject<std::uint16_t>(m_driverArea + 4 + static_cast<std::uint64_t>(ringSlot) * 2);
    ++m_lastAvailableIndex;
    if (head >= m_size)
        return false;

    // The caller reuses request across calls, so clear() keeps the descriptor
    // vector's capacity and avoids a per-request heap allocation.
    request.head = head;
    request.ringDescriptors = 1;
    request.descriptors.clear();

    std::uint16_t index = head;
    for (std::uint16_t guard = 0; guard < m_size; ++guard) {
        if (index >= m_size)
            return false;

        const VirtQueueDescriptor descriptor = readSplitDescriptor(m_descriptorArea, index);
        if (descriptor.flags & VirtqDescFlag::Indirect) {
            if (!expandIndirect(descriptor, request.descriptors))
                return false;
            return true; // An indirect descriptor is the whole chain.
        }

        request.descriptors.push_back(descriptor);
        if (!descriptor.hasNext())
            return true;
        index = descriptor.next;
    }

    return false;
}

void VirtQueue::pushUsedSplit(const VirtQueueRequest& request, std::uint32_t length)
{
    const std::uint16_t slot = static_cast<std::uint16_t>(m_usedIndex % m_size);
    const std::uint64_t element = m_deviceArea + 4 + static_cast<std::uint64_t>(slot) * UsedElementSize;
    writeObject<std::uint32_t>(element, request.head);
    writeObject<std::uint32_t>(element + 4, length);

    ++m_usedIndex;
    std::atomic_thread_fence(std::memory_order_release);
    writeObject<std::uint16_t>(m_deviceArea + 2, m_usedIndex);
}

bool VirtQueue::shouldInterruptSplit()
{
    if (m_usedIndex == m_lastSignalledUsedIndex)
        return false;
    m_lastSignalledUsedIndex = m_usedIndex;

    if (!m_eventIdx) {
        const std::uint16_t flags = readObject<std::uint16_t>(m_driverArea + 0);
        return (flags & VirtqRingFlag::AvailNoInterrupt) == 0;
    }

    const std::uint64_t usedEvent = m_driverArea + 4 + static_cast<std::uint64_t>(m_size) * 2;
    const std::uint16_t event = readObject<std::uint16_t>(usedEvent);
    const std::uint16_t old = m_signalledUsed;
    const bool valid = m_signalledUsedValid;
    m_signalledUsed = m_usedIndex;
    m_signalledUsedValid = true;
    return !valid || vringNeedEvent(event, m_usedIndex, old);
}

// ---------------------------------------------------------------------------
// Packed ring
// ---------------------------------------------------------------------------

bool VirtQueue::packedDescriptorAvailable(std::uint16_t flags) const
{
    const bool avail = (flags & VirtqDescFlag::Avail) != 0;
    const bool used = (flags & VirtqDescFlag::Used) != 0;
    return (avail != used) && (avail == m_availWrap);
}

bool VirtQueue::popPacked(VirtQueueRequest& request)
{
    const std::uint16_t headFlags = readObject<std::uint16_t>(m_descriptorArea + static_cast<std::uint64_t>(m_availPosition) * PackedDescriptorSize + 14);
    if (!packedDescriptorAvailable(headFlags)) {
        primeDriverNotifications();
        return false;
    }
    std::atomic_thread_fence(std::memory_order_acquire);

    request.descriptors.clear();

    std::uint16_t position = m_availPosition;
    bool wrap = m_availWrap;
    std::uint16_t descriptorCount = 0;
    std::uint16_t bufferId = 0;

    for (std::uint16_t guard = 0; guard < m_size; ++guard) {
        const std::uint64_t base = m_descriptorArea + static_cast<std::uint64_t>(position) * PackedDescriptorSize;
        const std::uint16_t flags = (guard == 0) ? headFlags : readObject<std::uint16_t>(base + 14);
        const std::uint64_t address = readObject<std::uint64_t>(base);
        const std::uint32_t length = readObject<std::uint32_t>(base + 8);
        bufferId = readObject<std::uint16_t>(base + 12);

        ++descriptorCount;
        if (++position >= m_size) {
            position = 0;
            wrap = !wrap;
        }

        if (flags & VirtqDescFlag::Indirect) {
            if (!expandIndirect({ address, length, static_cast<std::uint16_t>(flags & VirtqDescFlag::Write), 0 }, request.descriptors))
                return false;
            break;
        }

        request.descriptors.push_back({ address, length, static_cast<std::uint16_t>(flags & VirtqDescFlag::Write), 0 });
        if (!(flags & VirtqDescFlag::Next))
            break;
    }

    request.head = bufferId;
    request.ringDescriptors = descriptorCount;
    m_availPosition = position;
    m_availWrap = wrap;
    return true;
}

void VirtQueue::pushUsedPacked(const VirtQueueRequest& request, std::uint32_t length)
{
    const std::uint64_t base = m_descriptorArea + static_cast<std::uint64_t>(m_usedPosition) * PackedDescriptorSize;
    writeObject<std::uint64_t>(base, 0);
    writeObject<std::uint32_t>(base + 8, length);
    writeObject<std::uint16_t>(base + 12, request.head);

    std::uint16_t flags = 0;
    if (m_usedWrap)
        flags = static_cast<std::uint16_t>(VirtqDescFlag::Avail | VirtqDescFlag::Used);
    std::atomic_thread_fence(std::memory_order_release);
    writeObject<std::uint16_t>(base + 14, flags);

    const std::uint16_t consumed = request.ringDescriptors == 0 ? 1 : request.ringDescriptors;
    std::uint32_t next = static_cast<std::uint32_t>(m_usedPosition) + consumed;
    while (next >= m_size) {
        next -= m_size;
        m_usedWrap = !m_usedWrap;
    }
    m_usedPosition = static_cast<std::uint16_t>(next);
}

bool VirtQueue::shouldInterruptPacked()
{
    if (m_usedPosition == m_lastSignalledUsedIndex && m_usedWrap == m_lastSignalledWrap)
        return false;
    m_lastSignalledUsedIndex = m_usedPosition;
    m_lastSignalledWrap = m_usedWrap;

    const std::uint16_t flags = readObject<std::uint16_t>(m_driverArea + 2);
    if (flags == VirtqPackedEvent::Disable)
        return false;

    if (flags == VirtqPackedEvent::Desc && m_eventIdx) {
        const std::uint16_t offWrap = readObject<std::uint16_t>(m_driverArea + 0);
        std::int32_t off = offWrap & 0x7fff;
        if (m_usedWrap != ((offWrap >> 15) & 0x1))
            off -= m_size;

        const std::uint16_t old = m_signalledUsed;
        const bool valid = m_signalledUsedValid;
        m_signalledUsed = m_usedPosition;
        m_signalledUsedValid = true;
        return !valid || vringNeedEvent(static_cast<std::uint16_t>(off), m_usedPosition, old);
    }

    m_signalledUsed = m_usedPosition;
    m_signalledUsedValid = true;
    return true;
}

// ---------------------------------------------------------------------------
// Guest memory access
// ---------------------------------------------------------------------------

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

} // namespace tinyvmm
