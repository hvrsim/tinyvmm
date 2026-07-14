#pragma once

#include "platform/BlockDevice.h"

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace tinyvmm {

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

    void* m_handle { nullptr };
    std::uint64_t m_capacityBytes { 0 };
    std::uint32_t m_logicalBlockSize { 512 };
    bool m_readOnly { false };
};

} // namespace tinyvmm
