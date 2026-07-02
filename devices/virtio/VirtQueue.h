#pragma once

#include "devices/virtio/VirtioFeatures.h"

#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace tinyvmm {

// A single buffer within a request, already resolved out of the descriptor ring
// (and any indirect table). Devices only look at address/length/isWritable(), so
// they remain oblivious to the split vs packed ring layout.
struct VirtQueueDescriptor {
    std::uint64_t address { 0 };
    std::uint32_t length { 0 };
    std::uint16_t flags { 0 };
    std::uint16_t next { 0 };

    // Inlined: these are called per descriptor on the data path.
    [[nodiscard]] bool hasNext() const { return (flags & VirtqDescFlag::Next) != 0; }
    [[nodiscard]] bool isWritable() const { return (flags & VirtqDescFlag::Write) != 0; }
};

// One available buffer chain handed to a device. head is the split head index or
// the packed buffer id; ringDescriptors is how many slots the chain occupied in a
// packed ring (needed to advance the used index). descriptors is the flattened
// buffer list after indirect expansion.
struct VirtQueueRequest {
    std::uint16_t head { 0 };
    std::uint16_t ringDescriptors { 1 };
    std::vector<VirtQueueDescriptor> descriptors;
};

// A virtqueue that speaks both the split and packed layouts and implements the
// modern performance features: indirect descriptors, EVENT_IDX interrupt/kick
// suppression, IN_ORDER completion, and per-queue reset. The layout and feature
// set are latched from the negotiated driver features via configure().
class VirtQueue {
public:
    VirtQueue(std::span<std::uint8_t> guestRam, std::uint16_t size);

    void configure(std::uint64_t driverFeatures);
    void reset();
    void setSize(std::uint16_t size);
    void setEnabled(bool enabled);
    void setDescriptorArea(std::uint64_t address);
    void setDriverArea(std::uint64_t address);
    void setDeviceArea(std::uint64_t address);

    [[nodiscard]] std::uint16_t size() const { return m_size; }
    [[nodiscard]] bool enabled() const { return m_enabled; }
    [[nodiscard]] bool packed() const { return m_packed; }
    [[nodiscard]] std::uint64_t descriptorArea() const { return m_descriptorArea; }
    [[nodiscard]] std::uint64_t driverArea() const { return m_driverArea; }
    [[nodiscard]] std::uint64_t deviceArea() const { return m_deviceArea; }
    [[nodiscard]] std::uint16_t availableIndex() const { return m_lastAvailableIndex; }

    [[nodiscard]] bool popAvailable(VirtQueueRequest& request);
    void pushUsed(const VirtQueueRequest& request, std::uint32_t length);

    // Whether a used-buffer notification (interrupt) is warranted given the
    // entries pushed since the last call. Has the side effect of latching the
    // signalled-used watermark, mirroring QEMU's virtio_*_should_notify.
    [[nodiscard]] bool shouldInterrupt();

    template <typename T>
    [[nodiscard]] T readObject(std::uint64_t address) const
    {
        T value {};
        if (!read(address, { reinterpret_cast<std::uint8_t*>(&value), sizeof(T) }))
            return {};
        return value;
    }

    template <typename T>
    void writeObject(std::uint64_t address, T value)
    {
        static_cast<void>(write(address, { reinterpret_cast<const std::uint8_t*>(&value), sizeof(T) }));
    }

    [[nodiscard]] bool read(std::uint64_t address, std::span<std::uint8_t> destination) const;
    [[nodiscard]] bool write(std::uint64_t address, std::span<const std::uint8_t> source);
    [[nodiscard]] std::span<const std::uint8_t> readableBytes(std::uint64_t address, std::uint32_t length) const;
    [[nodiscard]] std::span<std::uint8_t> writableBytes(std::uint64_t address, std::uint32_t length);

private:
    [[nodiscard]] bool contains(std::uint64_t address, std::uint64_t length) const;
    [[nodiscard]] bool ready() const;

    // Split ring.
    [[nodiscard]] bool popSplit(VirtQueueRequest& request);
    void pushUsedSplit(const VirtQueueRequest& request, std::uint32_t length);
    [[nodiscard]] bool shouldInterruptSplit();
    [[nodiscard]] VirtQueueDescriptor readSplitDescriptor(std::uint64_t tableBase, std::uint16_t index) const;

    // Reads a 16-byte descriptor straight from guest RAM with no bounds check;
    // only valid for offsets already proven in-range (e.g. an indirect table that
    // contains() has validated as a whole).
    [[nodiscard]] VirtQueueDescriptor descriptorAt(std::uint64_t base) const;

    // Packed ring.
    [[nodiscard]] bool popPacked(VirtQueueRequest& request);
    void pushUsedPacked(const VirtQueueRequest& request, std::uint32_t length);
    [[nodiscard]] bool shouldInterruptPacked();
    [[nodiscard]] bool packedDescriptorAvailable(std::uint16_t flags) const;

    // Shared indirect-table expansion. Appends resolved buffers to out and returns
    // false on a malformed table.
    [[nodiscard]] bool expandIndirect(const VirtQueueDescriptor& indirect, std::vector<VirtQueueDescriptor>& out) const;

    // Re-arms driver-side notifications (split avail_event / packed device event
    // suppression) so the guest keeps kicking us.
    void primeDriverNotifications();

    std::span<std::uint8_t> m_guestRam;
    std::uint16_t m_size { 0 };
    std::uint16_t m_maxSize { 0 };
    bool m_enabled { false };

    std::uint64_t m_descriptorArea { 0 }; // Descriptor table (split) / ring (packed).
    std::uint64_t m_driverArea { 0 }; // Avail ring (split) / driver event suppress (packed).
    std::uint64_t m_deviceArea { 0 }; // Used ring (split) / device event suppress (packed).

    // Negotiated feature flags.
    bool m_packed { false };
    bool m_indirect { false };
    bool m_eventIdx { false };
    bool m_inOrder { false };

    // Split state.
    std::uint16_t m_lastAvailableIndex { 0 };
    std::uint16_t m_usedIndex { 0 };

    // Packed state.
    std::uint16_t m_availPosition { 0 };
    std::uint16_t m_usedPosition { 0 };
    bool m_availWrap { true };
    bool m_usedWrap { true };

    // Interrupt suppression watermark (EVENT_IDX).
    std::uint16_t m_signalledUsed { 0 };
    bool m_signalledUsedValid { false };
    std::uint16_t m_lastSignalledUsedIndex { 0 };
    bool m_lastSignalledWrap { true };
};

} // namespace tinyvmm
