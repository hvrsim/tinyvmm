#pragma once

#include "platform/BlockDevice.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace tinyvmm {

// A block device backed by a host file (a raw disk image or an ISO). All I/O is
// positioned (preadv/pwritev) on a single shared descriptor, which the kernel
// serves from independent threads without a shared cursor, so concurrent
// requests from the BlockPool run in parallel.
class FileBlockDevice final : public BlockDevice {
public:
    FileBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize);
    ~FileBlockDevice() override;

    FileBlockDevice(const FileBlockDevice&) = delete;
    FileBlockDevice& operator=(const FileBlockDevice&) = delete;

    [[nodiscard]] std::uint64_t capacityBytes() const override { return m_capacityBytes; }
    [[nodiscard]] std::uint32_t logicalBlockSize() const override { return m_logicalBlockSize; }
    [[nodiscard]] bool readOnly() const override { return m_readOnly; }

    [[nodiscard]] bool readv(std::uint64_t offset, std::span<const BlockSegment> segments) override;
    [[nodiscard]] bool writev(std::uint64_t offset, std::span<const BlockSegment> segments) override;
    [[nodiscard]] bool flush() override;

private:
    [[nodiscard]] bool withinCapacity(std::uint64_t offset, std::span<const BlockSegment> segments) const;

#if defined(_WIN32)
    void* m_handle { nullptr };
#else
    int m_fd { -1 };
#endif
    std::uint64_t m_capacityBytes { 0 };
    std::uint32_t m_logicalBlockSize { 512 };
    bool m_readOnly { false };
};

} // namespace tinyvmm
