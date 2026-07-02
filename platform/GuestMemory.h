#pragma once

#include "platform/MemoryRegion.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace tinyvmm {

// Owns a contiguous mmap-backed block of host memory for the guest's physical RAM.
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

// Maps a file read-only into host memory (firmware images such as OVMF). The
// mapping is exposed to the guest as a read-only MemoryRegion at a chosen base.
class MappedFile {
public:
    explicit MappedFile(std::string_view path);
    ~MappedFile();

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    MappedFile(MappedFile&&) noexcept;
    MappedFile& operator=(MappedFile&&) noexcept;

    [[nodiscard]] std::uint8_t* hostData() const { return m_hostData; }
    [[nodiscard]] std::size_t size() const { return m_size; }
    [[nodiscard]] MemoryRegion regionAt(std::uint64_t guestPhysicalBase) const
    {
        return { guestPhysicalBase, m_hostData, m_size, true };
    }

private:
    void release() noexcept;

    std::string m_path;
    std::uint8_t* m_hostData { nullptr };
    std::size_t m_size { 0 };
    void* m_fileHandle { nullptr };
    void* m_mappingHandle { nullptr };
};

} // namespace tinyvmm
