#include "platform/block/IoUringBlockDevice.h"

#include "platform/BlockBackend.h"
#include "platform/Logging.h"
#include "platform/block/FileBlockDevice.h"
#include "platform/linux/IoUring.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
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

    constexpr unsigned RingEntries = 8;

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

    [[nodiscard]] bool transfer(IoUring& ring, std::uint64_t offset, std::span<const BlockSegment> segments, bool writing)
    {
        const std::size_t maxBatch = static_cast<std::size_t>(IOV_MAX);
        std::vector<iovec> batch;
        batch.reserve(std::min(maxBatch, segments.size()));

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
            std::size_t first = 0;
            while (done < batchBytes) {
                const int moved = writing
                    ? ring.writev(offset + done, { batch.data() + first, batch.size() - first })
                    : ring.readv(offset + done, { batch.data() + first, batch.size() - first });
                if (moved <= 0)
                    return false;

                std::uint64_t advance = static_cast<std::uint64_t>(moved);
                done += advance;
                while (first < batch.size() && advance >= batch[first].iov_len) {
                    advance -= batch[first].iov_len;
                    ++first;
                }
                if (advance > 0 && first < batch.size()) {
                    batch[first].iov_base = static_cast<std::uint8_t*>(batch[first].iov_base) + advance;
                    batch[first].iov_len -= advance;
                }
            }
            offset += batchBytes;
        }
        return true;
    }

} // namespace

std::unique_ptr<BlockDevice> IoUringBlockDevice::create(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize)
{
    if (!IoUring::available())
        return nullptr;
    auto device = std::make_unique<IoUringBlockDevice>(path, readOnly, logicalBlockSize);
    try {
        auto ring = device->ringForThread();
        (void)ring;
    } catch (const std::runtime_error&) {
        return nullptr;
    }
    return device;
}

IoUringBlockDevice::IoUringBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize)
    : m_logicalBlockSize(logicalBlockSize ? logicalBlockSize : 512)
    , m_readOnly(readOnly)
{
    const std::string filePath(path);
    const int flags = (readOnly ? O_RDONLY : O_RDWR) | O_CLOEXEC;
    m_fd = ::open(filePath.c_str(), flags);
    if (m_fd < 0)
        throw std::runtime_error("cannot open disk image: " + filePath);

    m_capacityBytes = queryCapacity(m_fd, filePath);
    logInfo("block: {} ({} bytes, {}-byte blocks{}, io_uring)", filePath, m_capacityBytes,
        m_logicalBlockSize, readOnly ? ", read-only" : "");
}

IoUringBlockDevice::~IoUringBlockDevice()
{
    {
        std::lock_guard lock(m_ringMutex);
        m_rings.clear();
    }
    if (m_fd >= 0)
        ::close(m_fd);
}

std::shared_ptr<IoUring> IoUringBlockDevice::ringForThread()
{
    static thread_local std::unordered_map<const IoUringBlockDevice*, std::weak_ptr<IoUring>> rings;

    auto& weakRing = rings[this];
    if (auto ring = weakRing.lock())
        return ring;

    auto ring = std::make_shared<IoUring>(m_fd, RingEntries);
    {
        std::lock_guard lock(m_ringMutex);
        m_rings.push_back(ring);
    }
    weakRing = ring;
    return ring;
}

bool IoUringBlockDevice::withinCapacity(std::uint64_t offset, std::span<const BlockSegment> segments) const
{
    std::uint64_t total = 0;
    for (const BlockSegment& segment : segments) {
        if (segment.size > std::numeric_limits<std::uint64_t>::max() - total)
            return false;
        total += segment.size;
    }
    return offset <= m_capacityBytes && total <= m_capacityBytes - offset;
}

bool IoUringBlockDevice::readv(std::uint64_t offset, std::span<const BlockSegment> segments)
{
    if (!withinCapacity(offset, segments))
        return false;
    try {
        return transfer(*ringForThread(), offset, segments, false);
    } catch (const std::runtime_error&) {
        return false;
    }
}

bool IoUringBlockDevice::writev(std::uint64_t offset, std::span<const BlockSegment> segments)
{
    if (m_readOnly || !withinCapacity(offset, segments))
        return false;
    try {
        return transfer(*ringForThread(), offset, segments, true);
    } catch (const std::runtime_error&) {
        return false;
    }
}

bool IoUringBlockDevice::flush()
{
    if (m_readOnly)
        return true;
    try {
        return ringForThread()->fsyncData() == 0;
    } catch (const std::runtime_error&) {
        return false;
    }
}

std::unique_ptr<BlockDevice> createBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize)
{
    if (auto device = IoUringBlockDevice::create(path, readOnly, logicalBlockSize))
        return device;
    logInfo("block: io_uring unavailable; using positioned file I/O");
    return std::make_unique<FileBlockDevice>(path, readOnly, logicalBlockSize);
}

} // namespace tinyvmm
