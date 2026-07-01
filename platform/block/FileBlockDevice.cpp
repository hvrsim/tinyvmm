#include "platform/block/FileBlockDevice.h"

#include "platform/BlockBackend.h"
#include "platform/Logging.h"

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include <cerrno>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <linux/fs.h>

namespace tinyvmm {

namespace {

    [[nodiscard]] std::uint64_t queryCapacity(int fd, const std::string& path)
    {
        struct stat status {};
        if (::fstat(fd, &status) != 0)
            throw std::runtime_error("cannot stat disk image: " + path);

        if (S_ISBLK(status.st_mode)) {
            std::uint64_t size = 0;
            if (::ioctl(fd, BLKGETSIZE64, &size) != 0)
                throw std::runtime_error("cannot query block device size: " + path);
            return size;
        }
        return static_cast<std::uint64_t>(status.st_size);
    }

    // Positioned vector I/O that transfers every byte of segments or fails,
    // batching up to IOV_MAX buffers per syscall and re-issuing the remainder of
    // any short transfer.
    [[nodiscard]] bool transfer(int fd, std::uint64_t offset, std::span<const BlockSegment> segments, bool writing)
    {
        const std::size_t maxBatch = static_cast<std::size_t>(IOV_MAX);
        std::vector<iovec> batch;

        std::size_t index = 0;
        while (index < segments.size()) {
            batch.clear();
            std::uint64_t batchBytes = 0;
            std::size_t next = index;
            for (; next < segments.size() && batch.size() < maxBatch; ++next) {
                if (segments[next].size == 0)
                    continue;
                batch.push_back({ segments[next].data, segments[next].size });
                batchBytes += segments[next].size;
            }
            index = next;
            if (batch.empty())
                continue;

            std::uint64_t done = 0;
            while (done < batchBytes) {
                const ssize_t moved = writing
                    ? ::pwritev(fd, batch.data(), static_cast<int>(batch.size()), static_cast<off_t>(offset + done))
                    : ::preadv(fd, batch.data(), static_cast<int>(batch.size()), static_cast<off_t>(offset + done));
                if (moved < 0) {
                    if (errno == EINTR)
                        continue;
                    return false;
                }
                if (moved == 0)
                    return false;

                std::uint64_t advance = static_cast<std::uint64_t>(moved);
                done += advance;
                std::size_t consumed = 0;
                while (consumed < batch.size() && advance > 0) {
                    if (advance >= batch[consumed].iov_len) {
                        advance -= batch[consumed].iov_len;
                        ++consumed;
                    } else {
                        batch[consumed].iov_base = static_cast<std::uint8_t*>(batch[consumed].iov_base) + advance;
                        batch[consumed].iov_len -= advance;
                        advance = 0;
                    }
                }
                batch.erase(batch.begin(), batch.begin() + static_cast<std::ptrdiff_t>(consumed));
            }
            offset += batchBytes;
        }
        return true;
    }

} // namespace

FileBlockDevice::FileBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize)
    : m_logicalBlockSize(logicalBlockSize ? logicalBlockSize : 512)
    , m_readOnly(readOnly)
{
    const std::string filePath(path);
    const int flags = (readOnly ? O_RDONLY : O_RDWR) | O_CLOEXEC;
    m_fd = ::open(filePath.c_str(), flags);
    if (m_fd < 0)
        throw std::runtime_error("cannot open disk image: " + filePath);

    m_capacityBytes = queryCapacity(m_fd, filePath);
    logInfo("block: {} ({} bytes, {}-byte blocks{})", filePath, m_capacityBytes,
        m_logicalBlockSize, readOnly ? ", read-only" : "");
}

FileBlockDevice::~FileBlockDevice()
{
    if (m_fd >= 0)
        ::close(m_fd);
}

bool FileBlockDevice::withinCapacity(std::uint64_t offset, std::span<const BlockSegment> segments) const
{
    std::uint64_t total = 0;
    for (const BlockSegment& segment : segments)
        total += segment.size;
    return offset <= m_capacityBytes && total <= m_capacityBytes - offset;
}

bool FileBlockDevice::readv(std::uint64_t offset, std::span<const BlockSegment> segments)
{
    if (!withinCapacity(offset, segments))
        return false;
    return transfer(m_fd, offset, segments, false);
}

bool FileBlockDevice::writev(std::uint64_t offset, std::span<const BlockSegment> segments)
{
    if (m_readOnly || !withinCapacity(offset, segments))
        return false;
    return transfer(m_fd, offset, segments, true);
}

bool FileBlockDevice::flush()
{
    if (m_readOnly)
        return true;
    return ::fdatasync(m_fd) == 0;
}

// Backend factory (declared in platform/BlockBackend.h). Positioned file I/O is
// the only backend today; a Linux io_uring or Windows IO Ring backend would be
// selected here by host capability without touching callers.
std::unique_ptr<BlockDevice> createBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize)
{
    return std::make_unique<FileBlockDevice>(path, readOnly, logicalBlockSize);
}

} // namespace tinyvmm
