#pragma once

#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <vector>

namespace tinyvmm {

struct VirtQueueDescriptor {
    std::uint64_t address { 0 };
    std::uint32_t length { 0 };
    std::uint16_t flags { 0 };
    std::uint16_t next { 0 };

    [[nodiscard]] bool hasNext() const;
    [[nodiscard]] bool isWritable() const;
};

struct VirtQueueRequest {
    std::uint16_t head { 0 };
    std::vector<VirtQueueDescriptor> descriptors;
};

class VirtQueue {
public:
    VirtQueue(std::span<std::uint8_t> guestRam, std::uint16_t size);

    void reset();
    void setSize(std::uint16_t size);
    void setEnabled(bool enabled);
    void setDescriptorTable(std::uint64_t address);
    void setAvailableRing(std::uint64_t address);
    void setUsedRing(std::uint64_t address);

    [[nodiscard]] std::uint16_t size() const { return m_size; }
    [[nodiscard]] bool enabled() const { return m_enabled; }
    [[nodiscard]] std::uint64_t descriptorTable() const { return m_descriptorTable; }
    [[nodiscard]] std::uint64_t availableRing() const { return m_availableRing; }
    [[nodiscard]] std::uint64_t usedRing() const { return m_usedRing; }
    [[nodiscard]] std::uint16_t notifyOffset() const { return 0; }

    [[nodiscard]] std::optional<VirtQueueRequest> popAvailable();
    void pushUsed(std::uint16_t head, std::uint32_t length);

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
        if (!write(address, { reinterpret_cast<const std::uint8_t*>(&value), sizeof(T) }))
            return;
    }

    [[nodiscard]] bool read(std::uint64_t address, std::span<std::uint8_t> destination) const;
    [[nodiscard]] bool write(std::uint64_t address, std::span<const std::uint8_t> source);
    [[nodiscard]] std::span<const std::uint8_t> readableBytes(std::uint64_t address, std::uint32_t length) const;
    [[nodiscard]] std::span<std::uint8_t> writableBytes(std::uint64_t address, std::uint32_t length);

private:
    [[nodiscard]] bool contains(std::uint64_t address, std::uint64_t length) const;
    [[nodiscard]] VirtQueueDescriptor readDescriptor(std::uint16_t index) const;

    std::span<std::uint8_t> m_guestRam;
    std::uint16_t m_size { 0 };
    std::uint16_t m_maxSize { 0 };
    bool m_enabled { false };
    std::uint64_t m_descriptorTable { 0 };
    std::uint64_t m_availableRing { 0 };
    std::uint64_t m_usedRing { 0 };
    std::uint16_t m_lastAvailableIndex { 0 };
};

} // namespace tinyvmm
