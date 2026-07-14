#include "devices/virtio/VirtioScsi.h"

#include "platform/Logging.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace tinyvmm {

namespace {

    // SCSI status codes.
    constexpr std::uint8_t StatusGood = 0x00;
    constexpr std::uint8_t StatusCheckCondition = 0x02;

    // virtio-scsi transport response (VIRTIO_SCSI_S_OK).
    constexpr std::uint8_t ResponseOk = 0x00;

    // SCSI sense keys and additional sense codes.
    constexpr std::uint8_t SenseMediumError = 0x03;
    constexpr std::uint8_t SenseIllegalRequest = 0x05;
    constexpr std::uint8_t SenseDataProtect = 0x07;
    constexpr std::uint8_t AscInvalidCommand = 0x20;
    constexpr std::uint8_t AscLbaOutOfRange = 0x21;
    constexpr std::uint8_t AscInvalidField = 0x24;
    constexpr std::uint8_t AscWriteProtected = 0x27;
    constexpr std::uint8_t AscUnrecoveredRead = 0x11;

    // Wire sizes mirrored from the virtio-scsi config (cdb_size / sense_size).
    constexpr std::uint32_t CdbSize = 32;
    constexpr std::uint32_t SenseSize = 96;
    constexpr std::uint32_t RequestHeaderSize = 8 + 8 + 1 + 1 + 1 + CdbSize; // 51.
    constexpr std::uint32_t ResponseHeaderSize = 4 + 4 + 2 + 1 + 1 + SenseSize; // 108.

    // virtio_scsi_config field values.
    constexpr std::uint32_t SegMax = 128;
    constexpr std::uint32_t MaxSectors = 0xffff;
    constexpr std::uint32_t CmdPerLun = 128;
    constexpr std::uint32_t EventInfoSize = 16;

    void putLe16(std::uint8_t* out, std::uint16_t value)
    {
        out[0] = static_cast<std::uint8_t>(value);
        out[1] = static_cast<std::uint8_t>(value >> 8);
    }

    void putLe32(std::uint8_t* out, std::uint32_t value)
    {
        out[0] = static_cast<std::uint8_t>(value);
        out[1] = static_cast<std::uint8_t>(value >> 8);
        out[2] = static_cast<std::uint8_t>(value >> 16);
        out[3] = static_cast<std::uint8_t>(value >> 24);
    }

    void putBe16(std::uint8_t* out, std::uint16_t value)
    {
        out[0] = static_cast<std::uint8_t>(value >> 8);
        out[1] = static_cast<std::uint8_t>(value);
    }

    void putBe32(std::uint8_t* out, std::uint32_t value)
    {
        out[0] = static_cast<std::uint8_t>(value >> 24);
        out[1] = static_cast<std::uint8_t>(value >> 16);
        out[2] = static_cast<std::uint8_t>(value >> 8);
        out[3] = static_cast<std::uint8_t>(value);
    }

    void putBe64(std::uint8_t* out, std::uint64_t value)
    {
        for (int i = 0; i < 8; ++i)
            out[i] = static_cast<std::uint8_t>(value >> (56 - 8 * i));
    }

    [[nodiscard]] std::uint16_t getBe16(const std::uint8_t* in)
    {
        return static_cast<std::uint16_t>((in[0] << 8) | in[1]);
    }

    [[nodiscard]] std::uint32_t getBe32(const std::uint8_t* in)
    {
        return (static_cast<std::uint32_t>(in[0]) << 24) | (static_cast<std::uint32_t>(in[1]) << 16)
            | (static_cast<std::uint32_t>(in[2]) << 8) | in[3];
    }

    [[nodiscard]] std::uint64_t getBe64(const std::uint8_t* in)
    {
        std::uint64_t value = 0;
        for (int i = 0; i < 8; ++i)
            value = (value << 8) | in[i];
        return value;
    }

    [[nodiscard]] std::array<std::uint8_t, 18> makeSense(std::uint8_t key, std::uint8_t asc, std::uint8_t ascq)
    {
        std::array<std::uint8_t, 18> sense {};
        sense[0] = 0x70; // Current error, fixed format.
        sense[2] = static_cast<std::uint8_t>(key & 0x0f);
        sense[7] = 10; // Additional sense length (total 18).
        sense[12] = asc;
        sense[13] = ascq;
        return sense;
    }

    // Resolve a request's descriptor chain into the device-readable and
    // device-writable byte streams as host pointers into guest RAM.
    [[nodiscard]] bool buildStreams(const VirtQueueRequest& request, std::span<std::uint8_t> ram,
        std::vector<BlockSegment>& readable, std::vector<BlockSegment>& writable)
    {
        readable.reserve(request.descriptors.size());
        writable.reserve(request.descriptors.size());
        for (const VirtQueueDescriptor& descriptor : request.descriptors) {
            if (descriptor.length == 0)
                continue;
            if (descriptor.address > ram.size() || descriptor.length > ram.size() - descriptor.address)
                return false;

            const BlockSegment segment { ram.data() + descriptor.address, descriptor.length };
            if (descriptor.isWritable())
                writable.push_back(segment);
            else
                readable.push_back(segment);
        }
        return true;
    }

    [[nodiscard]] std::size_t streamLength(std::span<const BlockSegment> segments)
    {
        std::size_t total = 0;
        for (const BlockSegment& segment : segments)
            total += segment.size;
        return total;
    }

    // Copy up to count bytes out of the logical stream starting at skip.
    std::size_t gather(std::span<const BlockSegment> segments, std::size_t skip, std::uint8_t* out, std::size_t count)
    {
        std::size_t copied = 0;
        std::size_t position = 0;
        for (const BlockSegment& segment : segments) {
            if (copied >= count)
                break;
            const std::size_t end = position + segment.size;
            if (end > skip) {
                const std::size_t offset = skip > position ? skip - position : 0;
                const std::size_t n = std::min(segment.size - offset, count - copied);
                std::memcpy(out + copied, segment.data + offset, n);
                copied += n;
            }
            position = end;
        }
        return copied;
    }

    // Copy up to count bytes into the logical stream starting at skip.
    std::size_t scatter(std::span<const BlockSegment> segments, std::size_t skip, const std::uint8_t* in, std::size_t count)
    {
        std::size_t written = 0;
        std::size_t position = 0;
        for (const BlockSegment& segment : segments) {
            if (written >= count)
                break;
            const std::size_t end = position + segment.size;
            if (end > skip) {
                const std::size_t offset = skip > position ? skip - position : 0;
                const std::size_t n = std::min(segment.size - offset, count - written);
                std::memcpy(segment.data + offset, in + written, n);
                written += n;
            }
            position = end;
        }
        return written;
    }

    // Carve out the sub-region [skip, skip + max) of the logical stream as a list
    // of guest-memory segments for zero-copy disk I/O.
    [[nodiscard]] std::vector<BlockSegment> subStream(std::span<const BlockSegment> segments, std::size_t skip, std::size_t max)
    {
        std::vector<BlockSegment> out;
        out.reserve(segments.size());
        std::size_t position = 0;
        std::size_t taken = 0;
        for (const BlockSegment& segment : segments) {
            if (taken >= max)
                break;
            const std::size_t end = position + segment.size;
            if (end > skip) {
                const std::size_t offset = skip > position ? skip - position : 0;
                const std::size_t n = std::min(segment.size - offset, max - taken);
                if (n > 0)
                    out.push_back({ segment.data + offset, n });
                taken += n;
            }
            position = end;
        }
        return out;
    }

    void writeResponseHeader(std::span<const BlockSegment> writable, std::uint8_t status,
        std::span<const std::uint8_t> sense, std::uint32_t residual)
    {
        std::array<std::uint8_t, ResponseHeaderSize> response {};
        std::uint32_t senseLength = 0;
        if (status != StatusGood && !sense.empty()) {
            senseLength = static_cast<std::uint32_t>(std::min<std::size_t>(sense.size(), SenseSize));
            std::memcpy(response.data() + 12, sense.data(), senseLength);
        }
        putLe32(response.data() + 0, senseLength);
        putLe32(response.data() + 4, residual);
        // status_qualifier at [8..9] stays zero.
        response[10] = status;
        response[11] = ResponseOk;
        scatter(writable, 0, response.data(), ResponseHeaderSize);
    }

    VirtioPciDeviceConfig virtioScsiConfig(std::uint16_t requestQueues)
    {
        return {
            .virtioDeviceId = VirtioScsi::VirtioDeviceId,
            .classCode = 0x01, // Mass storage controller.
            .subclass = 0x00, // SCSI storage controller.
            .programmingInterface = 0x00,
            .queueCount = static_cast<std::uint16_t>(requestQueues + 2),
            .queueSize = VirtioScsi::QueueSize,
            .deviceFeatures = 0,
            .deviceConfigSize = 36,
        };
    }

} // namespace

VirtioScsi::VirtioScsi(std::unique_ptr<BlockDevice> device, BlockPool& pool, std::uint16_t requestQueues,
    bool cdrom, std::span<std::uint8_t> guestRam, MsiController* msi, EventController* events)
    : VirtioPciDevice(virtioScsiConfig(requestQueues ? requestQueues : 1), guestRam, msi, events)
    , m_device(std::move(device))
    , m_pool(pool)
    , m_requestQueues(requestQueues ? requestQueues : 1)
    , m_cdrom(cdrom)
{
    if (!m_device)
        throw std::runtime_error("virtio-scsi requires a block device");

    logInfo("virtio-scsi: {} ({} x {}-byte blocks, {} request queue{}{})",
        m_cdrom ? "cdrom" : "disk", m_device->blockCount(), m_device->logicalBlockSize(),
        m_requestQueues, m_requestQueues == 1 ? "" : "s", m_device->readOnly() ? ", read-only" : "");
}

std::uint64_t VirtioScsi::deviceConfigRead(std::uint64_t offset, std::uint8_t size) const
{
    std::array<std::uint8_t, 36> config {};
    putLe32(config.data() + 0, m_requestQueues);
    putLe32(config.data() + 4, SegMax);
    putLe32(config.data() + 8, MaxSectors);
    putLe32(config.data() + 12, CmdPerLun);
    putLe32(config.data() + 16, EventInfoSize);
    putLe32(config.data() + 20, SenseSize);
    putLe32(config.data() + 24, CdbSize);
    putLe16(config.data() + 28, 0); // max_channel.
    putLe16(config.data() + 30, 0); // max_target.
    putLe32(config.data() + 32, 0); // max_lun.

    std::uint64_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint64_t byteOffset = offset + i;
        if (byteOffset < config.size())
            value |= static_cast<std::uint64_t>(config[byteOffset]) << (8 * i);
    }
    return value;
}

void VirtioScsi::processQueue(std::uint16_t queueIndex, VirtQueue& queue)
{
    if (queueIndex == ControlQueue) {
        processControlQueue(queueIndex, queue);
        return;
    }
    if (queueIndex == EventQueue)
        return; // No asynchronous events are posted, so eventq buffers stay parked.

    processRequestQueue(queueIndex, queue);
}

void VirtioScsi::resetDevice()
{
    // resetTransport() has already quiesced every queue (so any straggler
    // completion is a no-op) and holds no queue lock here, so it is safe to wait
    // for in-flight disk I/O to finish before the driver reprograms the rings.
    m_pool.drain();
}

void VirtioScsi::processControlQueue(std::uint16_t queueIndex, VirtQueue& queue)
{
    bool interrupt = false;
    VirtQueueRequest request;
    while (queue.popAvailable(request)) {
        // A zeroed writable area reports VIRTIO_SCSI_S_OK / FUNCTION COMPLETE for
        // both the task-management and async-notification response layouts.
        std::uint32_t written = 0;
        for (const VirtQueueDescriptor& descriptor : request.descriptors) {
            if (!descriptor.isWritable() || descriptor.length == 0)
                continue;
            const std::span<std::uint8_t> bytes = queue.writableBytes(descriptor.address, descriptor.length);
            if (bytes.size() == descriptor.length)
                std::fill(bytes.begin(), bytes.end(), std::uint8_t { 0 });
            written += descriptor.length;
        }
        queue.pushUsed(request, written);
        interrupt = true;
    }
    if (interrupt)
        raiseQueueInterrupt(queueIndex);
}

void VirtioScsi::processRequestQueue(std::uint16_t queueIndex, VirtQueue& queue)
{
    bool interrupt = false;
    VirtQueueRequest request;
    while (queue.popAvailable(request)) {
        if (!handleRequest(queueIndex, queue, request))
            interrupt = true;
    }
    if (interrupt)
        raiseQueueInterrupt(queueIndex);
}

bool VirtioScsi::handleRequest(std::uint16_t queueIndex, VirtQueue& queue, const VirtQueueRequest& request)
{
    std::vector<BlockSegment> readable;
    std::vector<BlockSegment> writable;
    if (!buildStreams(request, guestRam(), readable, writable) || streamLength(writable) < ResponseHeaderSize) {
        queue.pushUsed(request, 0);
        return false;
    }

    const std::uint32_t dataInCapacity = static_cast<std::uint32_t>(streamLength(writable) - ResponseHeaderSize);

    std::array<std::uint8_t, RequestHeaderSize> header {};
    if (gather(readable, 0, header.data(), RequestHeaderSize) < RequestHeaderSize) {
        const auto sense = makeSense(SenseIllegalRequest, AscInvalidCommand, 0);
        completeInline(queue, request, writable, StatusCheckCondition, sense, {}, dataInCapacity);
        return false;
    }

    const std::uint8_t target = header[1];
    const std::uint16_t lun = static_cast<std::uint16_t>(((header[2] & 0x3f) << 8) | header[3]);
    const std::uint8_t* cdb = header.data() + 19;

    if (target != 0 || lun != 0) {
        if (cdb[0] == 0x12) { // INQUIRY to a missing LUN: report "not connected".
            std::array<std::uint8_t, 36> notConnected {};
            notConnected[0] = 0x7f; // Peripheral qualifier 3, device type 0x1f.
            notConnected[4] = 31;
            completeInline(queue, request, writable, StatusGood, {}, notConnected, dataInCapacity);
        } else {
            const auto sense = makeSense(SenseIllegalRequest, 0x25, 0); // LU not supported.
            completeInline(queue, request, writable, StatusCheckCondition, sense, {}, dataInCapacity);
        }
        return false;
    }

    const std::uint8_t opcode = cdb[0];
    const std::uint32_t blockSize = m_device->logicalBlockSize();

    bool isRead = false;
    bool isWrite = false;
    std::uint64_t lba = 0;
    std::uint64_t count = 0;
    switch (opcode) {
    case 0x08: // READ(6).
        isRead = true;
        lba = (static_cast<std::uint64_t>(cdb[1] & 0x1f) << 16) | (cdb[2] << 8) | cdb[3];
        count = cdb[4] != 0 ? cdb[4] : 256;
        break;
    case 0x28: // READ(10).
        isRead = true;
        lba = getBe32(cdb + 2);
        count = getBe16(cdb + 7);
        break;
    case 0xa8: // READ(12).
        isRead = true;
        lba = getBe32(cdb + 2);
        count = getBe32(cdb + 6);
        break;
    case 0x88: // READ(16).
        isRead = true;
        lba = getBe64(cdb + 2);
        count = getBe32(cdb + 10);
        break;
    case 0x0a: // WRITE(6).
        isWrite = true;
        lba = (static_cast<std::uint64_t>(cdb[1] & 0x1f) << 16) | (cdb[2] << 8) | cdb[3];
        count = cdb[4] != 0 ? cdb[4] : 256;
        break;
    case 0x2a: // WRITE(10).
        isWrite = true;
        lba = getBe32(cdb + 2);
        count = getBe16(cdb + 7);
        break;
    case 0xaa: // WRITE(12).
        isWrite = true;
        lba = getBe32(cdb + 2);
        count = getBe32(cdb + 6);
        break;
    case 0x8a: // WRITE(16).
        isWrite = true;
        lba = getBe64(cdb + 2);
        count = getBe32(cdb + 10);
        break;
    case 0x35: // SYNCHRONIZE CACHE(10).
    case 0x91: // SYNCHRONIZE CACHE(16).
        return submitIo(queueIndex, request, writable, {}, BlockOpType::Flush, 0, 0, dataInCapacity);
    default:
        break;
    }

    if (isRead || isWrite) {
        if (count == 0) {
            completeInline(queue, request, writable, StatusGood, {}, {}, dataInCapacity);
            return false;
        }

        const std::uint64_t blocks = m_device->blockCount();
        if (lba > blocks || count > blocks - lba) {
            const auto sense = makeSense(SenseIllegalRequest, AscLbaOutOfRange, 0);
            completeInline(queue, request, writable, StatusCheckCondition, sense, {}, dataInCapacity);
            return false;
        }

        if (isWrite && m_device->readOnly()) {
            const auto sense = makeSense(SenseDataProtect, AscWriteProtected, 0);
            completeInline(queue, request, writable, StatusCheckCondition, sense, {}, dataInCapacity);
            return false;
        }

        const std::uint64_t offset = lba * blockSize;
        const std::uint64_t length = count * blockSize;
        if (isRead) {
            const std::uint32_t transfer = static_cast<std::uint32_t>(std::min<std::uint64_t>(length, dataInCapacity));
            std::vector<BlockSegment> segments = subStream(writable, ResponseHeaderSize, transfer);
            return submitIo(queueIndex, request, writable, std::move(segments), BlockOpType::Read, offset, transfer, dataInCapacity);
        }

        const std::uint32_t dataOutCapacity = static_cast<std::uint32_t>(streamLength(readable) - RequestHeaderSize);
        const std::uint32_t transfer = static_cast<std::uint32_t>(std::min<std::uint64_t>(length, dataOutCapacity));
        std::vector<BlockSegment> segments = subStream(readable, RequestHeaderSize, transfer);
        return submitIo(queueIndex, request, writable, std::move(segments), BlockOpType::Write, offset, 0, dataInCapacity);
    }

    std::vector<std::uint8_t> dataIn;
    std::array<std::uint8_t, 18> sense {};
    const std::uint8_t status = executeCommand({ cdb, CdbSize }, dataIn, sense);
    completeInline(queue, request, writable, status, sense, dataIn, dataInCapacity);
    return false;
}

bool VirtioScsi::submitIo(std::uint16_t queueIndex, const VirtQueueRequest& request, std::span<const BlockSegment> writable,
    std::vector<BlockSegment> ioSegments, BlockOpType type, std::uint64_t offset, std::uint32_t dataInLength,
    std::uint32_t dataInCapacity)
{
    auto pending = std::make_shared<PendingRequest>();
    pending->queueIndex = queueIndex;
    pending->head = request.head;
    pending->ringDescriptors = request.ringDescriptors;
    pending->writable.assign(writable.begin(), writable.end());
    pending->dataInLength = dataInLength;
    pending->dataInCapacity = dataInCapacity;

    BlockOp op;
    op.device = m_device.get();
    op.type = type;
    op.offset = offset;
    op.segments = std::move(ioSegments);
    op.completion = [this, pending](bool success) { finishIo(*pending, success); };
    m_pool.submit(std::move(op));
    return true;
}

void VirtioScsi::finishIo(PendingRequest& pending, bool success)
{
    const std::uint8_t status = success ? StatusGood : StatusCheckCondition;
    const std::uint32_t dataIn = success ? pending.dataInLength : 0;
    const std::array<std::uint8_t, 18> sense = makeSense(SenseMediumError, AscUnrecoveredRead, 0);
    const std::span<const std::uint8_t> senseSpan = success ? std::span<const std::uint8_t> {} : std::span<const std::uint8_t> { sense };

    writeResponseHeader(pending.writable, status, senseSpan, pending.dataInCapacity - dataIn);

    VirtQueueRequest completion;
    completion.head = pending.head;
    completion.ringDescriptors = pending.ringDescriptors;
    completeRequest(pending.queueIndex, completion, ResponseHeaderSize + dataIn);
}

void VirtioScsi::completeInline(VirtQueue& queue, const VirtQueueRequest& request, std::span<const BlockSegment> writable,
    std::uint8_t status, std::span<const std::uint8_t> sense, std::span<const std::uint8_t> dataIn,
    std::uint32_t dataInCapacity)
{
    const std::uint32_t transferred = static_cast<std::uint32_t>(std::min<std::size_t>(dataIn.size(), dataInCapacity));
    if (transferred > 0)
        scatter(writable, ResponseHeaderSize, dataIn.data(), transferred);
    writeResponseHeader(writable, status, sense, dataInCapacity - transferred);
    queue.pushUsed(request, ResponseHeaderSize + transferred);
}

std::uint8_t VirtioScsi::executeCommand(std::span<const std::uint8_t> cdb, std::vector<std::uint8_t>& dataIn,
    std::array<std::uint8_t, 18>& sense) const
{
    const std::uint8_t opcode = cdb[0];
    const std::uint32_t blockSize = m_device->logicalBlockSize();
    const std::uint64_t blocks = m_device->blockCount();

    switch (opcode) {
    case 0x00: // TEST UNIT READY.
        return StatusGood;

    case 0x03: { // REQUEST SENSE: virtio-scsi auto-senses, so report no error.
        const auto current = makeSense(0, 0, 0);
        dataIn.assign(current.begin(), current.end());
        return StatusGood;
    }

    case 0x12: { // INQUIRY.
        if ((cdb[1] & 0x01) != 0) { // EVPD: vital product data page.
            const std::uint8_t page = cdb[2];
            if (page == 0x00) {
                dataIn = { 0x00, 0x00, 0x00, 0x03, 0x00, 0x80, 0x83 };
            } else if (page == 0x80) {
                const std::string_view serial = "TINYVMM00000001";
                dataIn.assign({ 0x00, 0x80, 0x00, static_cast<std::uint8_t>(serial.size()) });
                dataIn.insert(dataIn.end(), serial.begin(), serial.end());
            } else if (page == 0x83) {
                const std::string_view id = "TINYVMM SCSIDISK";
                std::vector<std::uint8_t> descriptor { 0x02, 0x01, 0x00, static_cast<std::uint8_t>(id.size()) };
                descriptor.insert(descriptor.end(), id.begin(), id.end());
                dataIn.assign({ 0x00, 0x83, 0x00, static_cast<std::uint8_t>(descriptor.size()) });
                dataIn.insert(dataIn.end(), descriptor.begin(), descriptor.end());
            } else {
                sense = makeSense(SenseIllegalRequest, AscInvalidField, 0);
                return StatusCheckCondition;
            }
            return StatusGood;
        }

        dataIn.assign(36, 0);
        dataIn[0] = 0x00; // Direct-access block device.
        dataIn[1] = 0x00; // Not removable.
        dataIn[2] = 0x05; // SPC-3.
        dataIn[3] = 0x02; // Response data format.
        dataIn[4] = 31; // Additional length.
        const std::string_view vendor = "TINYVMM ";
        const std::string_view product = m_cdrom ? "TINYVMM CD-ROM  " : "TINYVMM HARDDISK";
        const std::string_view revision = "0001";
        std::memcpy(dataIn.data() + 8, vendor.data(), vendor.size());
        std::memcpy(dataIn.data() + 16, product.data(), product.size());
        std::memcpy(dataIn.data() + 32, revision.data(), revision.size());
        return StatusGood;
    }

    case 0x1a: // MODE SENSE(6).
    case 0x5a: { // MODE SENSE(10).
        const bool isTen = opcode == 0x5a;
        const std::uint8_t deviceSpecific = m_device->readOnly() ? 0x80 : 0x00; // WP bit.

        std::vector<std::uint8_t> page(20, 0); // Caching mode page (0x08).
        page[0] = 0x08;
        page[1] = 0x12;
        // Advertise a write-back cache for writable disks (the host page cache,
        // made durable by SYNCHRONIZE CACHE -> fdatasync). Read caching stays on
        // (RCD = 0). A read-only ISO has no write cache.
        if (!m_device->readOnly())
            page[2] |= 0x04; // WCE: write cache enable.

        std::vector<std::uint8_t> body;
        if (isTen) {
            body.assign(8, 0);
            body[3] = deviceSpecific;
        } else {
            body.assign(4, 0);
            body[2] = deviceSpecific;
        }
        body.insert(body.end(), page.begin(), page.end());

        if (isTen)
            putBe16(body.data() + 0, static_cast<std::uint16_t>(body.size() - 2));
        else
            body[0] = static_cast<std::uint8_t>(body.size() - 1);

        dataIn = std::move(body);
        return StatusGood;
    }

    case 0x25: { // READ CAPACITY(10).
        dataIn.assign(8, 0);
        const std::uint64_t lastLba = blocks != 0 ? blocks - 1 : 0;
        putBe32(dataIn.data() + 0, lastLba > 0xffffffffull ? 0xffffffffu : static_cast<std::uint32_t>(lastLba));
        putBe32(dataIn.data() + 4, blockSize);
        return StatusGood;
    }

    case 0x9e: { // SERVICE ACTION IN(16).
        if ((cdb[1] & 0x1f) == 0x10) { // READ CAPACITY(16).
            dataIn.assign(32, 0);
            const std::uint64_t lastLba = blocks != 0 ? blocks - 1 : 0;
            putBe64(dataIn.data() + 0, lastLba);
            putBe32(dataIn.data() + 8, blockSize);
            return StatusGood;
        }
        sense = makeSense(SenseIllegalRequest, AscInvalidCommand, 0);
        return StatusCheckCondition;
    }

    case 0xa0: { // REPORT LUNS: a single LUN 0.
        dataIn.assign(16, 0);
        putBe32(dataIn.data() + 0, 8); // LUN list length.
        return StatusGood;
    }

    case 0x1b: // START STOP UNIT.
    case 0x1e: // PREVENT ALLOW MEDIUM REMOVAL.
        return StatusGood;

    default:
        sense = makeSense(SenseIllegalRequest, AscInvalidCommand, 0);
        return StatusCheckCondition;
    }
}

} // namespace tinyvmm
