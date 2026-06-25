#include "devices/virtio/VirtioNet.h"

#include "core/Logging.h"
#include "devices/virtio/VirtioFeatures.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

#if !defined(_WIN32)
#include <poll.h>
#endif

namespace tinyvmm {

namespace {

    constexpr std::uint16_t QueueCount = 3;
    constexpr std::size_t MaxFrameSize = 65550;
    constexpr std::size_t MaxPendingFrames = 1024;
    constexpr std::size_t MaxControlBytes = 4096;
    constexpr std::uint16_t LinkStatusUp = 1;

    constexpr std::uint64_t FeatureCsum = std::uint64_t { 1 } << 0;
    constexpr std::uint64_t FeatureGuestCsum = std::uint64_t { 1 } << 1;
    constexpr std::uint64_t FeatureMac = std::uint64_t { 1 } << 5;
    constexpr std::uint64_t FeatureGuestTso4 = std::uint64_t { 1 } << 7;
    constexpr std::uint64_t FeatureGuestTso6 = std::uint64_t { 1 } << 8;
    constexpr std::uint64_t FeatureGuestEcn = std::uint64_t { 1 } << 9;
    constexpr std::uint64_t FeatureHostTso4 = std::uint64_t { 1 } << 11;
    constexpr std::uint64_t FeatureHostTso6 = std::uint64_t { 1 } << 12;
    constexpr std::uint64_t FeatureHostEcn = std::uint64_t { 1 } << 13;
    constexpr std::uint64_t FeatureMrgRxbuf = std::uint64_t { 1 } << 15;
    constexpr std::uint64_t FeatureStatus = std::uint64_t { 1 } << 16;
    constexpr std::uint64_t FeatureCtrlVq = std::uint64_t { 1 } << 17;
    constexpr std::uint64_t FeatureCtrlRx = std::uint64_t { 1 } << 18;
    constexpr std::uint64_t FeatureCtrlVlan = std::uint64_t { 1 } << 19;
    constexpr std::uint64_t FeatureGuestAnnounce = std::uint64_t { 1 } << 21;
    constexpr std::uint64_t FeatureCtrlMacAddr = std::uint64_t { 1 } << 23;
    constexpr std::uint64_t FeatureGuestHdrLen = std::uint64_t { 1 } << 59;

    constexpr std::uint8_t CtrlClassRx = 0;
    constexpr std::uint8_t CtrlClassMac = 1;
    constexpr std::uint8_t CtrlClassVlan = 2;
    constexpr std::uint8_t CtrlClassAnnounce = 3;
    constexpr std::uint8_t CtrlClassMq = 4;
    constexpr std::uint8_t CtrlClassGuestOffloads = 5;
    constexpr std::uint8_t CtrlOk = 0;
    constexpr std::uint8_t CtrlErr = 1;

    constexpr std::uint8_t CtrlRxPromisc = 0;
    constexpr std::uint8_t CtrlRxAllmulti = 1;
    constexpr std::uint8_t CtrlRxAlluni = 2;
    constexpr std::uint8_t CtrlRxNomulti = 3;
    constexpr std::uint8_t CtrlRxNouni = 4;
    constexpr std::uint8_t CtrlRxNobcast = 5;
    constexpr std::uint8_t CtrlMacTableSet = 0;
    constexpr std::uint8_t CtrlMacAddrSet = 1;
    constexpr std::uint8_t CtrlVlanAdd = 0;
    constexpr std::uint8_t CtrlVlanDel = 1;
    constexpr std::uint8_t CtrlAnnounceAck = 0;
    constexpr std::uint8_t CtrlGuestOffloadsSet = 0;

    constexpr std::uint64_t DeviceFeatures = FeatureCsum | FeatureGuestCsum
        | FeatureMac | FeatureGuestTso4 | FeatureGuestTso6 | FeatureGuestEcn
        | FeatureHostTso4 | FeatureHostTso6 | FeatureHostEcn
        | FeatureStatus | FeatureCtrlVq | FeatureCtrlRx | FeatureCtrlVlan | FeatureGuestAnnounce
        | FeatureCtrlMacAddr | FeatureGuestHdrLen;

    constexpr std::size_t BaseHeaderSize = 10;
    constexpr std::size_t MergeableHeaderSize = 12;
    constexpr std::size_t ModernHeaderSize = 12;
    constexpr std::uint32_t NetConfigSize = 12;

    VirtioPciDeviceConfig virtioNetConfig()
    {
        return {
            .virtioDeviceId = VirtioNet::VirtioDeviceId,
            .classCode = 0x02, // Network controller.
            .subclass = 0x00, // Ethernet controller.
            .programmingInterface = 0x00,
            .queueCount = QueueCount,
            .queueSize = VirtioNet::QueueSize,
            .deviceFeatures = DeviceFeatures,
            .deviceConfigSize = NetConfigSize,
        };
    }

    void appendLe16(std::vector<std::uint8_t>& bytes, std::uint16_t value)
    {
        bytes.push_back(static_cast<std::uint8_t>(value));
        bytes.push_back(static_cast<std::uint8_t>(value >> 8));
    }

    void writeLe16(std::vector<std::uint8_t>& bytes, std::size_t offset, std::uint16_t value)
    {
        if (offset + 2 > bytes.size())
            return;
        bytes[offset] = static_cast<std::uint8_t>(value);
        bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    }

    void waitForReadableDescriptor(int descriptor)
    {
#if defined(_WIN32)
        static_cast<void>(descriptor);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
#else
        if (descriptor < 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return;
        }

        pollfd pollDescriptor {
            .fd = descriptor,
            .events = POLLIN,
            .revents = 0,
        };
        int result = 0;
        do {
            result = ::poll(&pollDescriptor, 1, 100);
        } while (result < 0 && errno == EINTR);
#endif
    }

} // namespace

VirtioNet::VirtioNet(std::unique_ptr<NetworkBackend> backend, std::span<std::uint8_t> guestRam,
    MsiController* msi, std::array<std::uint8_t, 6> mac)
    : VirtioPciDevice(virtioNetConfig(), guestRam, msi)
    , m_backend(std::move(backend))
    , m_mac(mac)
{
    if (!m_backend)
        throw std::runtime_error("virtio-net requires a network backend");

    logInfo("virtio-net: TAP {} mac={:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
        m_backend->name(), m_mac[0], m_mac[1], m_mac[2], m_mac[3], m_mac[4], m_mac[5]);
    m_receiveThread = std::thread(&VirtioNet::receiveLoop, this);
}

VirtioNet::~VirtioNet()
{
    stopReceiveLoop();
}

std::uint64_t VirtioNet::deviceConfigRead(std::uint64_t offset, std::uint8_t size) const
{
    std::array<std::uint8_t, 12> config {};
    std::copy(m_mac.begin(), m_mac.end(), config.begin());
    config[6] = static_cast<std::uint8_t>(LinkStatusUp);
    config[7] = static_cast<std::uint8_t>(LinkStatusUp >> 8);
    config[8] = 1; // max_virtqueue_pairs.
    config[9] = 0;
    config[10] = 0; // mtu: 0 means unspecified.
    config[11] = 0;

    std::uint64_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint64_t byteOffset = offset + i;
        if (byteOffset < config.size())
            value |= static_cast<std::uint64_t>(config[byteOffset]) << (i * 8);
    }
    return value;
}

void VirtioNet::deviceConfigWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    if (offset >= 6)
        return;

    const std::uint64_t end = std::min<std::uint64_t>(offset + size, m_mac.size());
    for (std::uint64_t byteOffset = offset; byteOffset < end; ++byteOffset)
        m_mac[byteOffset] = static_cast<std::uint8_t>(value >> ((byteOffset - offset) * 8));
}

void VirtioNet::resetDevice()
{
    std::lock_guard lock(m_mutex);
    m_receiveRequests.clear();
    m_pendingFrames.clear();
}

void VirtioNet::resetQueue(std::uint16_t queueIndex)
{
    std::lock_guard lock(m_mutex);
    if (static_cast<QueueIndex>(queueIndex) == QueueIndex::Receive)
        m_receiveRequests.clear();
}

void VirtioNet::processQueue(std::uint16_t queueIndex, VirtQueue& virtQueue)
{
    {
        std::lock_guard lock(m_mutex);
        switch (static_cast<QueueIndex>(queueIndex)) {
        case QueueIndex::Receive:
            processReceiveQueue(virtQueue);
            break;
        case QueueIndex::Transmit:
            processTransmitQueue(virtQueue);
            break;
        case QueueIndex::Control:
            processControlQueue(virtQueue);
            break;
        }
    }

    raiseQueueInterrupt(queueIndex);
}

void VirtioNet::receiveLoop()
{
    std::vector<std::uint8_t> packet(MaxFrameSize + m_backend->virtioNetHeaderSize());
    while (!m_stopReceiveThread.load(std::memory_order_acquire)) {
        bool madeProgress = false;
        while (!m_stopReceiveThread.load(std::memory_order_acquire)) {
            const std::size_t size = m_backend->read(packet);
            if (size == 0)
                break;

            madeProgress = true;
            {
                std::lock_guard transportLock(transportMutex());
                std::lock_guard lock(m_mutex);
                if (m_pendingFrames.size() >= MaxPendingFrames) {
                    ++m_rxDropped;
                    continue;
                }
                m_pendingFrames.emplace_back(packet.begin(), packet.begin() + static_cast<std::ptrdiff_t>(size));
                flushReceiveQueue();
                raiseQueueInterrupt(static_cast<std::uint16_t>(QueueIndex::Receive));
            }
        }

        if (!madeProgress)
            waitForReadableDescriptor(m_backend->descriptor());
    }
}

void VirtioNet::stopReceiveLoop()
{
    m_stopReceiveThread.store(true, std::memory_order_release);
    if (m_receiveThread.joinable())
        m_receiveThread.join();
}

void VirtioNet::processReceiveQueue(VirtQueue& virtQueue)
{
    while (std::optional<VirtQueueRequest> request = virtQueue.popAvailable())
        m_receiveRequests.push_back(std::move(*request));
    flushReceiveQueue();
}

void VirtioNet::processTransmitQueue(VirtQueue& virtQueue)
{
    while (std::optional<VirtQueueRequest> request = virtQueue.popAvailable()) {
        const bool ok = transmitFrame(virtQueue, *request);
        if (!ok && m_txDropped++ == 0)
            logWarning("virtio-net: dropping transmit frames because the TAP backend is not writable or the guest packet is malformed");
        virtQueue.pushUsed(*request, 0);
    }
}

void VirtioNet::processControlQueue(VirtQueue& virtQueue)
{
    while (std::optional<VirtQueueRequest> request = virtQueue.popAvailable()) {
        static_cast<void>(handleControlCommand(virtQueue, *request));
        virtQueue.pushUsed(*request, 1);
    }
}

void VirtioNet::flushReceiveQueue()
{
    VirtQueue& receiveQueue = queue(static_cast<std::uint16_t>(QueueIndex::Receive));
    while (!m_pendingFrames.empty() && !m_receiveRequests.empty()) {
        VirtQueueRequest request = std::move(m_receiveRequests.front());
        std::size_t requiredLength = m_pendingFrames.front().size();
        if (m_backend->virtioNetHeaderSize() == MergeableHeaderSize && virtioHeaderSize() == BaseHeaderSize) {
            if (requiredLength < MergeableHeaderSize)
                break;
            requiredLength -= 2;
        } else if (m_backend->virtioNetHeaderSize() != virtioHeaderSize()) {
            break;
        }
        if (writableBytes(request) < requiredLength)
            break;

        m_receiveRequests.pop_front();
        std::vector<std::uint8_t> frame = std::move(m_pendingFrames.front());
        m_pendingFrames.pop_front();

        const std::uint32_t usedLength = receiveFrame(receiveQueue, request, frame);
        receiveQueue.pushUsed(request, usedLength);
    }
}

bool VirtioNet::transmitFrame(VirtQueue& virtQueue, const VirtQueueRequest& request)
{
    std::vector<std::uint8_t> bytes;
    bytes.reserve(MaxFrameSize + m_backend->virtioNetHeaderSize());
    if (!appendReadableBytes(virtQueue, request, 0, MaxFrameSize + virtioHeaderSize(), bytes))
        return false;
    if (bytes.size() <= virtioHeaderSize() || bytes.size() > MaxFrameSize + virtioHeaderSize())
        return false;

    if (m_backend->virtioNetHeaderSize() == virtioHeaderSize())
        return m_backend->write(bytes);

    if (m_backend->virtioNetHeaderSize() == MergeableHeaderSize && virtioHeaderSize() == BaseHeaderSize) {
        std::vector<std::uint8_t> packet;
        packet.reserve(bytes.size() + 2);
        packet.insert(packet.end(), bytes.begin(), bytes.begin() + BaseHeaderSize);
        appendLe16(packet, 0);
        packet.insert(packet.end(), bytes.begin() + BaseHeaderSize, bytes.end());
        return m_backend->write(packet);
    }

    return false;
}

std::uint32_t VirtioNet::receiveFrame(VirtQueue& virtQueue, const VirtQueueRequest& request, std::span<const std::uint8_t> frame)
{
    std::vector<std::uint8_t> bytes;
    bytes.reserve(frame.size());
    if (m_backend->virtioNetHeaderSize() == virtioHeaderSize()) {
        bytes.insert(bytes.end(), frame.begin(), frame.end());
    } else if (m_backend->virtioNetHeaderSize() == MergeableHeaderSize && virtioHeaderSize() == BaseHeaderSize) {
        if (frame.size() < MergeableHeaderSize)
            return 0;
        bytes.insert(bytes.end(), frame.begin(), frame.begin() + BaseHeaderSize);
        bytes.insert(bytes.end(), frame.begin() + MergeableHeaderSize, frame.end());
    } else {
        return 0;
    }

    if (mergeableRxBuffers())
        writeLe16(bytes, 10, 1);

    if (!copyToWritableDescriptors(virtQueue, request, bytes))
        return 0;
    return static_cast<std::uint32_t>(bytes.size());
}

bool VirtioNet::handleControlCommand(VirtQueue& virtQueue, const VirtQueueRequest& request)
{
    std::vector<std::uint8_t> command;
    if (!appendReadableBytes(virtQueue, request, 0, MaxControlBytes, command))
        return false;
    if (command.size() < 2 || command.size() > MaxControlBytes)
        return false;

    std::uint8_t status = CtrlOk;
    const std::uint8_t clazz = command[0];
    const std::uint8_t commandId = command[1];

    if (clazz == CtrlClassMac && commandId == CtrlMacAddrSet && command.size() >= 8) {
        std::copy_n(command.begin() + 2, m_mac.size(), m_mac.begin());
    } else if (clazz == CtrlClassMq) {
        status = CtrlErr;
    } else if (clazz == CtrlClassRx
        && (commandId == CtrlRxPromisc || commandId == CtrlRxAllmulti || commandId == CtrlRxAlluni
            || commandId == CtrlRxNomulti || commandId == CtrlRxNouni || commandId == CtrlRxNobcast)) {
    } else if (clazz == CtrlClassMac && commandId == CtrlMacTableSet) {
    } else if (clazz == CtrlClassVlan && (commandId == CtrlVlanAdd || commandId == CtrlVlanDel)) {
    } else if (clazz == CtrlClassAnnounce && commandId == CtrlAnnounceAck) {
    } else if (clazz == CtrlClassGuestOffloads && commandId == CtrlGuestOffloadsSet) {
    } else {
        status = CtrlErr;
    }

    for (const VirtQueueDescriptor& descriptor : request.descriptors) {
        if (!descriptor.isWritable() || descriptor.length == 0)
            continue;
        virtQueue.writeObject<std::uint8_t>(descriptor.address, status);
        return true;
    }
    return false;
}

std::uint16_t VirtioNet::virtioHeaderSize() const
{
    return ((driverFeatures() & VirtioFeature::Version1) != 0 || mergeableRxBuffers()) ? ModernHeaderSize : BaseHeaderSize;
}

bool VirtioNet::mergeableRxBuffers() const
{
    return (driverFeatures() & FeatureMrgRxbuf) != 0;
}

std::size_t VirtioNet::writableBytes(const VirtQueueRequest& request) const
{
    std::size_t size = 0;
    for (const VirtQueueDescriptor& descriptor : request.descriptors) {
        if (descriptor.isWritable())
            size += descriptor.length;
    }
    return size;
}

bool VirtioNet::copyToWritableDescriptors(VirtQueue& virtQueue, const VirtQueueRequest& request, std::span<const std::uint8_t> bytes)
{
    std::size_t copied = 0;
    for (const VirtQueueDescriptor& descriptor : request.descriptors) {
        if (!descriptor.isWritable())
            continue;
        const std::size_t count = std::min<std::size_t>(descriptor.length, bytes.size() - copied);
        if (count != 0 && !virtQueue.write(descriptor.address, bytes.subspan(copied, count)))
            return false;
        copied += count;
        if (copied == bytes.size())
            return true;
    }
    return copied == bytes.size();
}

bool VirtioNet::appendReadableBytes(VirtQueue& virtQueue, const VirtQueueRequest& request, std::size_t skipBytes, std::size_t maxBytes, std::vector<std::uint8_t>& bytes)
{
    std::size_t skip = skipBytes;
    for (const VirtQueueDescriptor& descriptor : request.descriptors) {
        if (descriptor.isWritable())
            continue;
        if (skip >= descriptor.length) {
            skip -= descriptor.length;
            continue;
        }

        const std::span<const std::uint8_t> source = virtQueue.readableBytes(
            descriptor.address + skip, descriptor.length - static_cast<std::uint32_t>(skip));
        if (source.size() != descriptor.length - skip)
            return false;
        if (bytes.size() > maxBytes)
            return false;
        if (source.size() > maxBytes - bytes.size())
            return false;
        bytes.insert(bytes.end(), source.begin(), source.end());
        skip = 0;
    }
    return skip == 0;
}

} // namespace tinyvmm
