#include "devices/virtio/VirtioNet.h"

#include "devices/virtio/VirtioFeatures.h"
#include "platform/Logging.h"
#include "platform/VhostNet.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace tinyvmm {

namespace {

    constexpr std::size_t MaxFrameSize = 65550;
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
    constexpr std::uint64_t FeatureMq = std::uint64_t { 1 } << 22;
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
    constexpr std::uint8_t CtrlMqVqPairsSet = 0;

    constexpr std::uint64_t BaseDeviceFeatures = FeatureMac | FeatureStatus | FeatureCtrlVq
        | FeatureCtrlRx | FeatureCtrlVlan | FeatureGuestAnnounce | FeatureCtrlMacAddr;
    constexpr std::uint64_t OffloadFeatures = FeatureCsum | FeatureGuestCsum
        | FeatureGuestTso4 | FeatureGuestTso6 | FeatureGuestEcn
        | FeatureHostTso4 | FeatureHostTso6 | FeatureHostEcn | FeatureGuestHdrLen;
    constexpr std::uint64_t VhostTransportFeatures = VirtioFeature::Version1
        | VirtioFeature::IndirectDesc | VirtioFeature::EventIdx;

    constexpr std::size_t BaseHeaderSize = 10;
    constexpr std::size_t MergeableHeaderSize = 12;
    constexpr std::size_t ModernHeaderSize = 12;
    constexpr std::uint32_t NetConfigSize = 12;

    [[nodiscard]] bool allBackendsSupportOffloads(const std::vector<std::unique_ptr<NetworkBackend>>& backends)
    {
        return std::ranges::all_of(backends, [](const std::unique_ptr<NetworkBackend>& backend) {
            return backend && backend->supportsVirtioNetOffloads();
        });
    }

    VirtioPciDeviceConfig virtioNetConfig(std::uint16_t queuePairs,
        const std::vector<std::unique_ptr<NetworkBackend>>& backends, bool vhostOffload)
    {
        const std::uint64_t features = BaseDeviceFeatures
            | (!vhostOffload && allBackendsSupportOffloads(backends) ? OffloadFeatures : 0)
            | (queuePairs > 1 ? FeatureMq : 0);
        return {
            .virtioDeviceId = VirtioNet::VirtioDeviceId,
            .classCode = 0x02, // Network controller.
            .subclass = 0x00, // Ethernet controller.
            .programmingInterface = 0x00,
            .queueCount = static_cast<std::uint16_t>(2 * queuePairs + 1),
            .queueSize = VirtioNet::QueueSize,
            .deviceFeatures = features,
            .transportFeatures = vhostOffload ? VhostTransportFeatures : VirtioFeature::ModernRing,
            .deviceConfigSize = NetConfigSize,
        };
    }

} // namespace

VirtioNet::VirtioNet(std::vector<std::unique_ptr<NetworkBackend>> backends, std::uint16_t queuePairs,
    std::span<std::uint8_t> guestRam, MsiController* msi, EventController* events, bool vhostOffload,
    std::array<std::uint8_t, 6> mac)
    : VirtioPciDevice(virtioNetConfig(queuePairs ? queuePairs : 1, backends, vhostOffload), guestRam, msi, events)
    , m_events(events)
    , m_vhostOffload(vhostOffload)
    , m_queuePairs(queuePairs ? queuePairs : 1)
    , m_mac(mac)
{
    if (backends.size() != m_queuePairs)
        throw std::runtime_error("virtio-net requires one network backend per queue pair");

    m_pairs.reserve(m_queuePairs);
    for (std::unique_ptr<NetworkBackend>& backend : backends) {
        if (!backend)
            throw std::runtime_error("virtio-net requires a network backend");
        auto pair = std::make_unique<QueuePair>();
        pair->backend = std::move(backend);
        m_pairs.push_back(std::move(pair));
    }
    m_vhost.resize(m_queuePairs);

    m_activePairs = 1;
    m_backendHeaderSize = m_pairs.front()->backend->virtioNetHeaderSize();

    logInfo("virtio-net: backend={} queues={} mac={:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
        m_pairs.front()->backend->name(), m_queuePairs, m_mac[0], m_mac[1], m_mac[2], m_mac[3], m_mac[4], m_mac[5]);
    logInfo("virtio-net: vhost-net={}",
        !m_vhostOffload ? "disabled" : m_events && std::ranges::all_of(m_pairs, [](const std::unique_ptr<QueuePair>& pair) {
            return pair->backend->supportsKernelOffload();
        })
            ? "eligible"
            : "unavailable");

    const bool vhostEligible = m_vhostOffload && m_events && m_backendHeaderSize == ModernHeaderSize
        && std::ranges::all_of(m_pairs, [](const std::unique_ptr<QueuePair>& pair) {
               return pair->backend->supportsKernelOffload();
           });
    if (vhostEligible) {
        for (std::uint16_t i = 1; i < m_queuePairs; ++i) {
            if (!m_pairs[i]->backend->setQueueActive(false))
                throw std::runtime_error("virtio-net could not detach an inactive TAP queue");
            m_pairs[i]->backendActive = false;
        }
    }
    if (!vhostEligible) {
        for (std::uint16_t i = 0; i < m_queuePairs; ++i)
            startReceiveLoop(i);
    }
}

VirtioNet::~VirtioNet()
{
    stopReceiveLoops();
}

bool VirtioNet::multiqueueNegotiated() const
{
    return (driverFeatures() & FeatureMq) != 0;
}

std::uint16_t VirtioNet::effectiveQueuePairs() const
{
    return multiqueueNegotiated() ? m_queuePairs : 1;
}

std::uint16_t VirtioNet::controlQueueIndex() const
{
    // Without VIRTIO_NET_F_MQ the device is a single pair, so the control queue is
    // virtqueue 2; with MQ it follows all max_virtqueue_pairs pairs.
    return static_cast<std::uint16_t>(2 * effectiveQueuePairs());
}

std::uint16_t VirtioNet::backendHeaderSize() const
{
    return m_backendHeaderSize;
}

std::uint64_t VirtioNet::deviceConfigRead(std::uint64_t offset, std::uint8_t size) const
{
    std::array<std::uint8_t, NetConfigSize> config {};
    {
        std::lock_guard lock(m_stateMutex);
        std::copy(m_mac.begin(), m_mac.end(), config.begin());
    }
    config[6] = static_cast<std::uint8_t>(LinkStatusUp);
    config[7] = static_cast<std::uint8_t>(LinkStatusUp >> 8);
    config[8] = static_cast<std::uint8_t>(m_queuePairs); // max_virtqueue_pairs.
    config[9] = static_cast<std::uint8_t>(m_queuePairs >> 8);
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

    std::lock_guard lock(m_stateMutex);
    const std::uint64_t end = std::min<std::uint64_t>(offset + size, m_mac.size());
    for (std::uint64_t byteOffset = offset; byteOffset < end; ++byteOffset)
        m_mac[byteOffset] = static_cast<std::uint8_t>(value >> ((byteOffset - offset) * 8));
}

void VirtioNet::resetDevice()
{
    for (std::uint16_t pair = 0; pair < m_queuePairs; ++pair)
        stopVhost(pair);
    setActiveQueuePairs(1);
    for (std::unique_ptr<QueuePair>& pair : m_pairs)
        pair->bufferPosted.notify_one();
}

void VirtioNet::resetQueue(std::uint16_t queueIndex)
{
    const std::uint16_t pair = static_cast<std::uint16_t>(queueIndex / 2);
    if (pair < m_queuePairs)
        stopVhost(pair);
}

void VirtioNet::beforeQueueKick(std::uint16_t queueIndex)
{
    const std::uint16_t pair = static_cast<std::uint16_t>(queueIndex / 2);
    if (pair < effectiveQueuePairs())
        tryStartVhost(pair);
}

bool VirtioNet::queueKickOffloaded(std::uint16_t queueIndex) const
{
    const std::uint16_t pair = static_cast<std::uint16_t>(queueIndex / 2);
    return pair < m_pairs.size() && m_pairs[pair]->vhostActive.load(std::memory_order_acquire);
}

void VirtioNet::processQueue(std::uint16_t queueIndex, VirtQueue& virtQueue)
{
    if (queueIndex == controlQueueIndex()) {
        processControlQueue(virtQueue);
        raiseQueueInterrupt(queueIndex);
        return;
    }

    const std::uint16_t pair = static_cast<std::uint16_t>(queueIndex / 2);
    if (pair >= effectiveQueuePairs())
        return;

    if ((queueIndex & 1) != 0) {
        processTransmitQueue(pair, virtQueue);
        raiseQueueInterrupt(queueIndex);
    } else {
        // Receive doorbell: the guest posted RX buffers. Wake the RX thread, which
        // pops and fills them and raises the interrupt after delivering frames.
        m_pairs[pair]->bufferPosted.notify_one();
    }
}

void VirtioNet::receiveLoop(std::uint16_t pair)
{
    QueuePair& queuePair = *m_pairs[pair];
    const std::uint16_t rxIndex = receiveQueueIndex(pair);
    VirtQueueRequest held;
    bool haveHeld = false;
    std::vector<NetSegment> segments;
    std::vector<std::uint8_t> bounce;
    std::vector<std::uint8_t> scratch;

    while (!m_stopReceiveThreads.load(std::memory_order_acquire)) {
        if (queuePair.vhostActive.load(std::memory_order_acquire)) {
            std::unique_lock lock(queuePair.mutex);
            queuePair.bufferPosted.wait_for(lock, std::chrono::milliseconds(100), [&] {
                return m_stopReceiveThreads.load(std::memory_order_acquire)
                    || !queuePair.vhostActive.load(std::memory_order_acquire);
            });
            continue;
        }

        queuePair.backend->waitReadable(100);
        if (m_stopReceiveThreads.load(std::memory_order_acquire))
            break;

        bool delivered = false;
        for (;;) {
            if (!haveHeld)
                withQueue(rxIndex, [&] { haveHeld = queue(rxIndex).popAvailable(held); });
            if (!haveHeld) {
                // No RX buffer posted by the guest; wait until it adds some.
                std::unique_lock lock(queuePair.mutex);
                queuePair.bufferPosted.wait_for(lock, std::chrono::milliseconds(100));
                break;
            }

            std::size_t received = 0;
            if (backendHeaderSize() == virtioHeaderSize()) {
                buildWritableSegments(held, segments);
                if (segments.empty()) {
                    // Malformed buffer: drop it so the queue keeps draining.
                    withQueue(rxIndex, [&] { queue(rxIndex).pushUsed(held, 0); });
                    haveHeld = false;
                    delivered = true;
                    continue;
                }
                received = queuePair.backend->readv(segments); // Zero-copy scatter into guest RAM.
            } else {
                if (bounce.size() < MaxFrameSize + backendHeaderSize())
                    bounce.resize(MaxFrameSize + backendHeaderSize());
                const std::size_t got = queuePair.backend->read(bounce);
                if (got != 0)
                    received = copyFrameToGuest(held, { bounce.data(), got }, scratch);
            }

            if (received == 0)
                break; // No frame waiting; keep the buffer for next time.

            withQueue(rxIndex, [&] { queue(rxIndex).pushUsed(held, static_cast<std::uint32_t>(received)); });
            haveHeld = false;
            delivered = true;
        }

        if (delivered)
            withQueue(rxIndex, [&] { raiseQueueInterrupt(rxIndex); });
    }
}

void VirtioNet::startReceiveLoop(std::uint16_t pair)
{
    if (pair >= m_pairs.size() || m_pairs[pair]->receiveThread.joinable())
        return;
    m_pairs[pair]->receiveThread = std::thread(&VirtioNet::receiveLoop, this, pair);
}

void VirtioNet::stopReceiveLoops()
{
    m_stopReceiveThreads.store(true, std::memory_order_release);
    dropVhostOffload();
    for (std::unique_ptr<QueuePair>& pair : m_pairs) {
        if (pair->backend)
            pair->backend->shutdown();
        pair->bufferPosted.notify_one();
    }
    for (std::unique_ptr<QueuePair>& pair : m_pairs) {
        if (pair->receiveThread.joinable())
            pair->receiveThread.join();
    }
}

void VirtioNet::dropVhostOffload()
{
    for (std::uint16_t pair = 0; pair < m_vhost.size(); ++pair)
        stopVhost(pair);
}

void VirtioNet::buildWritableSegments(const VirtQueueRequest& request, std::vector<NetSegment>& segments) const
{
    segments.clear();
    segments.reserve(request.descriptors.size());
    const std::span<std::uint8_t> ram = guestRam();
    for (const VirtQueueDescriptor& descriptor : request.descriptors) {
        if (!descriptor.isWritable() || descriptor.length == 0)
            continue;
        if (descriptor.address > ram.size() || descriptor.length > ram.size() - descriptor.address) {
            segments.clear();
            return;
        }
        segments.push_back({ ram.data() + descriptor.address, descriptor.length });
    }
}

std::size_t VirtioNet::copyFrameToGuest(const VirtQueueRequest& request, std::span<const std::uint8_t> frame, std::vector<std::uint8_t>& scratch) const
{
    // Reached only on a header-size mismatch (legacy guest, no VERSION_1): the
    // backend header is 12 bytes but the virtio header is 10, so drop the extra 2.
    if (frame.size() < MergeableHeaderSize)
        return 0;
    scratch.clear();
    scratch.insert(scratch.end(), frame.begin(), frame.begin() + BaseHeaderSize);
    scratch.insert(scratch.end(), frame.begin() + MergeableHeaderSize, frame.end());

    const std::span<std::uint8_t> ram = guestRam();
    std::size_t copied = 0;
    for (const VirtQueueDescriptor& descriptor : request.descriptors) {
        if (!descriptor.isWritable() || descriptor.length == 0)
            continue;
        if (copied >= scratch.size())
            break;
        if (descriptor.address > ram.size() || descriptor.length > ram.size() - descriptor.address)
            return 0;
        const std::size_t n = std::min<std::size_t>(descriptor.length, scratch.size() - copied);
        std::memcpy(ram.data() + descriptor.address, scratch.data() + copied, n);
        copied += n;
    }
    return copied;
}

void VirtioNet::processTransmitQueue(std::uint16_t pair, VirtQueue& virtQueue)
{
    VirtQueueRequest request;
    while (virtQueue.popAvailable(request)) {
        const bool ok = transmitFrame(pair, virtQueue, request);
        if (!ok && m_txDropped.fetch_add(1, std::memory_order_relaxed) == 0)
            logWarning("virtio-net: dropping transmit frames because the TAP backend is not writable or the guest packet is malformed");
        virtQueue.pushUsed(request, 0);
    }
}

bool VirtioNet::transmitFrame(std::uint16_t pair, VirtQueue& virtQueue, const VirtQueueRequest& request)
{
    NetworkBackend& backend = *m_pairs[pair]->backend;

    if (backendHeaderSize() == virtioHeaderSize()) {
        // Zero-copy gather straight from the guest's readable descriptors.
        std::vector<NetSegment>& segments = m_pairs[pair]->txSegments;
        segments.clear();
        std::size_t total = 0;
        const std::span<std::uint8_t> ram = guestRam();
        for (const VirtQueueDescriptor& descriptor : request.descriptors) {
            if (descriptor.isWritable() || descriptor.length == 0)
                continue;
            if (descriptor.address > ram.size() || descriptor.length > ram.size() - descriptor.address)
                return false;
            segments.push_back({ ram.data() + descriptor.address, descriptor.length });
            total += descriptor.length;
        }
        if (total <= virtioHeaderSize() || total > MaxFrameSize + virtioHeaderSize())
            return false;
        return backend.writev(segments);
    }

    // Header mismatch (legacy guest): gather + adjust through a buffer.
    std::vector<std::uint8_t> bytes;
    bytes.reserve(MaxFrameSize + backendHeaderSize());
    if (!appendReadableBytes(virtQueue, request, 0, MaxFrameSize + virtioHeaderSize(), bytes))
        return false;
    if (bytes.size() <= virtioHeaderSize() || bytes.size() > MaxFrameSize + virtioHeaderSize())
        return false;

    if (backendHeaderSize() == MergeableHeaderSize && virtioHeaderSize() == BaseHeaderSize) {
        std::vector<std::uint8_t> packet;
        packet.reserve(bytes.size() + 2);
        packet.insert(packet.end(), bytes.begin(), bytes.begin() + BaseHeaderSize);
        packet.push_back(0);
        packet.push_back(0);
        packet.insert(packet.end(), bytes.begin() + BaseHeaderSize, bytes.end());
        return backend.write(packet);
    }
    return false;
}

void VirtioNet::processControlQueue(VirtQueue& virtQueue)
{
    VirtQueueRequest request;
    while (virtQueue.popAvailable(request))
        static_cast<void>(handleControlCommand(virtQueue, request));
}

void VirtioNet::setActiveQueuePairs(std::uint16_t pairs)
{
    std::lock_guard lock(m_stateMutex);
    const std::uint16_t target = std::clamp<std::uint16_t>(pairs, 1, m_queuePairs);
    if (target == m_activePairs)
        return;

    if (target < m_activePairs) {
        for (std::uint16_t i = target; i < m_activePairs; ++i)
            stopVhost(i);
    }
    m_activePairs = target;
}

void VirtioNet::tryStartVhost(std::uint16_t pair)
{
    if (!m_vhostOffload || !m_events || pair >= m_pairs.size())
        return;
    QueuePair& queuePair = *m_pairs[pair];
    std::lock_guard pairLock(queuePair.mutex);
    if (m_vhost[pair])
        return;
    if (queuePair.vhostUnavailable.load(std::memory_order_acquire)) {
        if (!queuePair.backendActive) {
            if (!queuePair.backend->setQueueActive(true))
                return;
            queuePair.backendActive = true;
        }
        startReceiveLoop(pair);
        return;
    }
    if (!queuePair.backend->supportsKernelOffload() || m_backendHeaderSize != ModernHeaderSize)
        return;

    const std::uint16_t rxIndex = receiveQueueIndex(pair);
    const std::uint16_t txIndex = transmitQueueIndex(pair);
    if (txIndex >= queueCount())
        return;

    const auto rxMsi = queueMsiMessage(rxIndex);
    const auto txMsi = queueMsiMessage(txIndex);
    if (!rxMsi || !txMsi)
        return;

    VhostNetConfig config;
    config.guestRam = guestRam();
    config.features = driverFeatures();
    config.events = m_events;
    config.queues.reserve(2);

    const auto appendQueue = [&](std::uint16_t queueIndex, const MsiMessage& msi) -> bool {
        VirtQueue& virtQueue = queue(queueIndex);
        if (!virtQueue.enabled() || virtQueue.packed() || virtQueue.descriptorArea() == 0
            || virtQueue.driverArea() == 0 || virtQueue.deviceArea() == 0)
            return false;
        config.queues.push_back({
            .index = static_cast<std::uint32_t>(config.queues.size()),
            .size = virtQueue.size(),
            .packed = virtQueue.packed(),
            .descriptorArea = virtQueue.descriptorArea(),
            .driverArea = virtQueue.driverArea(),
            .deviceArea = virtQueue.deviceArea(),
            .availableIndex = virtQueue.availableIndex(),
            .notifyAddress = queueNotifyAddress(queueIndex),
            .backendHandle = queuePair.backend->pollHandle(),
            .msiAddress = msi.address,
            .msiData = msi.data,
        });
        return true;
    };

    if (!appendQueue(rxIndex, *rxMsi) || !appendQueue(txIndex, *txMsi))
        return;

    if (!queuePair.backendActive) {
        if (!queuePair.backend->setQueueActive(true)) {
            queuePair.vhostUnavailable.store(true, std::memory_order_release);
            return;
        }
        queuePair.backendActive = true;
    }
    queuePair.vhostActive.store(true, std::memory_order_release);
    queuePair.bufferPosted.notify_one();
    std::unique_ptr<VhostNetAccelerator> accelerator;
    try {
        accelerator = createVhostNetAccelerator(config);
    } catch (const std::exception& error) {
        logWarning("virtio-net: vhost-net=unavailable queue_pair={} reason={}", pair, error.what());
        queuePair.vhostUnavailable.store(true, std::memory_order_release);
    }
    if (!accelerator) {
        queuePair.vhostActive.store(false, std::memory_order_release);
        queuePair.bufferPosted.notify_one();
        queuePair.vhostUnavailable.store(true, std::memory_order_release);
        startReceiveLoop(pair);
        return;
    }

    m_vhost[pair] = std::move(accelerator);
    logInfo("virtio-net: vhost-net=enabled queue_pair={}", pair);
}

void VirtioNet::stopVhost(std::uint16_t pair)
{
    if (pair >= m_pairs.size())
        return;
    QueuePair& queuePair = *m_pairs[pair];
    std::lock_guard pairLock(queuePair.mutex);
    m_vhost[pair].reset();
    queuePair.vhostActive.store(false, std::memory_order_release);
    if (pair != 0 && queuePair.backendActive) {
        static_cast<void>(queuePair.backend->setQueueActive(false));
        queuePair.backendActive = false;
    }
    queuePair.bufferPosted.notify_one();
}

bool VirtioNet::handleControlCommand(VirtQueue& virtQueue, const VirtQueueRequest& request)
{
    std::vector<std::uint8_t> command;
    if (!appendReadableBytes(virtQueue, request, 0, 4096, command))
        return false;
    if (command.size() < 2 || command.size() > 4096)
        return false;

    std::uint8_t status = CtrlOk;
    const std::uint8_t clazz = command[0];
    const std::uint8_t commandId = command[1];

    if (clazz == CtrlClassMac && commandId == CtrlMacAddrSet && command.size() >= 8) {
        std::lock_guard lock(m_stateMutex);
        std::copy_n(command.begin() + 2, m_mac.size(), m_mac.begin());
    } else if (clazz == CtrlClassMq && commandId == CtrlMqVqPairsSet && command.size() >= 4) {
        const std::uint16_t pairs = static_cast<std::uint16_t>(command[2] | (command[3] << 8));
        if (pairs >= 1 && pairs <= m_queuePairs)
            setActiveQueuePairs(pairs);
        else
            status = CtrlErr;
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
        virtQueue.pushUsed(request, 1);
        return true;
    }
    virtQueue.pushUsed(request, 0);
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
