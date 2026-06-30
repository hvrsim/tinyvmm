#include "devices/virtio/VirtioBlk.h"

#include "core/Logging.h"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <string>

namespace tinyvmm {

namespace {

    constexpr std::uint8_t SectorShift = 9; // 512 bytes.
    constexpr std::uint32_t SectorSize = 512;

    constexpr std::uint32_t BlkTypeIn = 0;
    constexpr std::uint32_t BlkTypeOut = 1;
    constexpr std::uint8_t BlkStatusOk = 0;
    constexpr std::uint8_t BlkStatusIoErr = 1;
    constexpr std::uint8_t BlkStatusUnsupported = 2;
    constexpr std::uint32_t BlkConfigSize = 8;

    constexpr std::uint64_t BlkFeatureReadOnly = std::uint64_t { 1 } << 5; // VIRTIO_BLK_F_RO.

    VirtioPciDeviceConfig virtioBlkConfig(bool readOnly)
    {
        return {
            .virtioDeviceId = VirtioBlk::VirtioDeviceId,
            .classCode = 0x01, // Mass storage controller.
            .subclass = 0x00, // SCSI-like legacy class used by virtio-blk.
            .programmingInterface = 0x00,
            .queueCount = 1,
            .queueSize = VirtioBlk::QueueSize,
            .deviceFeatures = readOnly ? BlkFeatureReadOnly : 0,
            .deviceConfigSize = BlkConfigSize,
        };
    }

    [[nodiscard]] bool rangeFitsDisk(std::uint64_t sector, std::uint32_t length, std::uint64_t capacitySectors)
    {
        if ((length & (SectorSize - 1)) != 0)
            return false;
        const std::uint64_t sectorCount = length >> SectorShift;
        return sector <= capacitySectors && sectorCount <= capacitySectors - sector;
    }

} // namespace

VirtioBlk::VirtioBlk(std::string_view diskPath, bool readOnly, std::span<std::uint8_t> guestRam, MsiController* msi)
    : VirtioPciDevice(virtioBlkConfig(readOnly), guestRam, msi)
    , m_disk(std::string(diskPath), std::ios::in | (readOnly ? std::ios::openmode {} : std::ios::out) | std::ios::binary)
    , m_readOnly(readOnly)
{
    if (!m_disk)
        throw std::runtime_error("cannot open disk image: " + std::string(diskPath));

    m_disk.seekg(0, std::ios::end);
    const std::streampos size = m_disk.tellg();
    if (size == std::streampos(-1))
        throw std::runtime_error("cannot determine disk image size: " + std::string(diskPath));

    m_capacitySectors = static_cast<std::uint64_t>(static_cast<std::streamoff>(size)) >> SectorShift;
    m_disk.seekg(0, std::ios::beg);

    logInfo("virtio-blk: {} ({} sectors{})", diskPath, m_capacitySectors, readOnly ? ", read-only" : "");
}

std::uint64_t VirtioBlk::deviceConfigRead(std::uint64_t offset, std::uint8_t size) const
{
    std::uint64_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint64_t byteOffset = offset + i;
        if (byteOffset < sizeof(m_capacitySectors))
            value |= ((m_capacitySectors >> (byteOffset * 8)) & 0xff) << (i * 8);
    }
    return value;
}

void VirtioBlk::processQueue(std::uint16_t queueIndex, VirtQueue& queue)
{
    while (std::optional<VirtQueueRequest> request = queue.popAvailable()) {
        const std::uint32_t usedLength = processRequest(queue, *request);
        queue.pushUsed(*request, usedLength);
    }
    raiseQueueInterrupt(queueIndex);
}

std::uint32_t VirtioBlk::processRequest(VirtQueue& queue, const VirtQueueRequest& request)
{
    if (request.descriptors.size() < 2)
        return 0;

    const VirtQueueDescriptor& header = request.descriptors.front();
    const VirtQueueDescriptor& status = request.descriptors.back();
    if (header.isWritable() || header.length < 16 || !status.isWritable() || status.length == 0)
        return 0;

    const std::uint32_t type = queue.readObject<std::uint32_t>(header.address);
    std::uint64_t sector = queue.readObject<std::uint64_t>(header.address + 8);
    std::uint8_t statusValue = type == BlkTypeIn || (type == BlkTypeOut && !m_readOnly) ? BlkStatusOk : BlkStatusUnsupported;
    std::uint32_t usedLength = 0;

    for (std::size_t i = 1; i + 1 < request.descriptors.size(); ++i) {
        const VirtQueueDescriptor& data = request.descriptors[i];
        bool ok = false;

        if (type == BlkTypeIn && data.isWritable())
            ok = readSectors(queue, sector, data);
        else if (type == BlkTypeOut && !m_readOnly && !data.isWritable())
            ok = writeSectors(queue, sector, data);
        else
            statusValue = BlkStatusUnsupported;

        if (!ok && statusValue == BlkStatusOk)
            statusValue = BlkStatusIoErr;
        if (statusValue != BlkStatusOk)
            break;

        if (type == BlkTypeIn)
            usedLength += data.length;
        sector += data.length >> SectorShift;
    }

    if (type == BlkTypeOut && statusValue == BlkStatusOk)
        m_disk.flush();

    queue.writeObject<std::uint8_t>(status.address, statusValue);
    return usedLength + 1;
}

bool VirtioBlk::readSectors(VirtQueue& queue, std::uint64_t sector, const VirtQueueDescriptor& descriptor)
{
    if (!rangeFitsDisk(sector, descriptor.length, m_capacitySectors))
        return false;

    std::span<std::uint8_t> destination = queue.writableBytes(descriptor.address, descriptor.length);
    if (destination.size() != descriptor.length)
        return false;

    m_disk.clear();
    m_disk.seekg(static_cast<std::streamoff>(sector * SectorSize), std::ios::beg);
    if (!m_disk)
        return false;

    m_disk.read(reinterpret_cast<char*>(destination.data()), destination.size());
    const std::streamsize bytesRead = m_disk.gcount();
    if (bytesRead < 0)
        return false;

    const auto validBytes = static_cast<std::size_t>(bytesRead);
    if (validBytes < destination.size())
        std::fill(destination.begin() + validBytes, destination.end(), 0);
    return !m_disk.bad();
}

bool VirtioBlk::writeSectors(VirtQueue& queue, std::uint64_t sector, const VirtQueueDescriptor& descriptor)
{
    if (!rangeFitsDisk(sector, descriptor.length, m_capacitySectors))
        return false;

    std::span<const std::uint8_t> source = queue.readableBytes(descriptor.address, descriptor.length);
    if (source.size() != descriptor.length)
        return false;

    m_disk.clear();
    m_disk.seekp(static_cast<std::streamoff>(sector * SectorSize), std::ios::beg);
    if (!m_disk)
        return false;

    m_disk.write(reinterpret_cast<const char*>(source.data()), source.size());
    return static_cast<bool>(m_disk);
}

} // namespace tinyvmm
