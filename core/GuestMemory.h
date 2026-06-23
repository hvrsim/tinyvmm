#pragma once

#include "core/MemoryRegion.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace tinyvmm {

// Owns a contiguous block of host memory that backs the guest's physical RAM.
// Allocation is platform-specific (mmap / VirtualAlloc) but the interface is not.
class GuestMemory {
public:
    explicit GuestMemory(std::size_t sizeBytes);
    ~GuestMemory();

    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;
    GuestMemory(GuestMemory&&) noexcept;
    GuestMemory& operator=(GuestMemory&&) noexcept;

    [[nodiscard]] std::uint8_t* hostData() const { return m_hostData; }
    [[nodiscard]] std::size_t size() const { return m_size; }
    [[nodiscard]] std::uint64_t guestBase() const { return m_guestBase; }
    [[nodiscard]] std::span<std::uint8_t> bytes() const { return { m_hostData, m_size }; }
    [[nodiscard]] MemoryRegion region() const { return { m_guestBase, m_hostData, m_size, false }; }

private:
    void release() noexcept;

    std::uint8_t* m_hostData { nullptr };
    std::size_t m_size { 0 };
    std::uint64_t m_guestBase { 0 };
};

} // namespace tinyvmm
