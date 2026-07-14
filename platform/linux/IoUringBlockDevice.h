#pragma once

#include "platform/BlockDevice.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tinyvmm {

class IoUring;

// Linux block backend using one io_uring per BlockPool worker. Per-thread rings
// avoid a shared submission lock, and each ring registers the disk fd once so
// steady-state reads, writes, and flushes submit compact SQEs with a fixed file.
class IoUringBlockDevice final : public BlockDevice {
public:
    [[nodiscard]] static std::unique_ptr<BlockDevice> create(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize);

    IoUringBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize);
    ~IoUringBlockDevice() override;

    IoUringBlockDevice(const IoUringBlockDevice&) = delete;
    IoUringBlockDevice& operator=(const IoUringBlockDevice&) = delete;

    [[nodiscard]] std::uint64_t capacityBytes() const override { return m_capacityBytes; }
    [[nodiscard]] std::uint32_t logicalBlockSize() const override { return m_logicalBlockSize; }
    [[nodiscard]] bool readOnly() const override { return m_readOnly; }

    [[nodiscard]] bool readv(std::uint64_t offset, std::span<const BlockSegment> segments) override;
    [[nodiscard]] bool writev(std::uint64_t offset, std::span<const BlockSegment> segments) override;
    [[nodiscard]] bool flush() override;

private:
    [[nodiscard]] bool withinCapacity(std::uint64_t offset, std::span<const BlockSegment> segments) const;
    [[nodiscard]] std::shared_ptr<IoUring> ringForThread();

    int m_fd { -1 };
    std::uint64_t m_capacityBytes { 0 };
    std::uint32_t m_logicalBlockSize { 512 };
    bool m_readOnly { false };
    std::mutex m_ringMutex;
    std::vector<std::shared_ptr<IoUring>> m_rings;
};

} // namespace tinyvmm
