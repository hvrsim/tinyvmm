#pragma once

#include <cstdint>
#include <span>

namespace tinyvmm {

// A scatter/gather segment describing one contiguous host buffer (typically a
// window into guest RAM). The block layer transfers data straight in and out of
// these buffers, so an I/O never copies through an intermediate bounce buffer.
struct BlockSegment {
    std::uint8_t* data { nullptr };
    std::size_t size { 0 };
};

// Abstract, thread-safe block storage backing a single disk image. Every method
// may be called concurrently from many threads: implementations must use
// positioned I/O (no shared file cursor) so the multithreaded BlockPool can keep
// several requests in flight at once.
class BlockDevice {
public:
    virtual ~BlockDevice() = default;

    [[nodiscard]] virtual std::uint64_t capacityBytes() const = 0;
    [[nodiscard]] virtual std::uint32_t logicalBlockSize() const = 0;
    [[nodiscard]] virtual bool readOnly() const = 0;

    // Scatter a read from byte offset into the segments, or gather a write of the
    // segments to offset. Both transfer the full segment span or fail. flush()
    // makes previously written data durable.
    [[nodiscard]] virtual bool readv(std::uint64_t offset, std::span<const BlockSegment> segments) = 0;
    [[nodiscard]] virtual bool writev(std::uint64_t offset, std::span<const BlockSegment> segments) = 0;
    [[nodiscard]] virtual bool flush() = 0;

    [[nodiscard]] std::uint64_t blockCount() const
    {
        const std::uint32_t blockSize = logicalBlockSize();
        return blockSize ? capacityBytes() / blockSize : 0;
    }
};

} // namespace tinyvmm
