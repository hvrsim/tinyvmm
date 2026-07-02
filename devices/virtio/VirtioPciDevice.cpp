#include "devices/virtio/VirtioPciDevice.h"

#include "devices/virtio/VirtioFeatures.h"
#include "platform/InterruptController.h"

#include <algorithm>
#include <array>

namespace tinyvmm {

namespace {

    constexpr std::uint16_t ModernDeviceIdBase = 0x1040;
    constexpr std::uint32_t NotifyCapabilityOffset = 0x1000;
    constexpr std::uint32_t NotifyCapabilityMultiplier = 4;

    constexpr std::uint64_t DeviceFeatureSelect = 0x00;
    constexpr std::uint64_t DeviceFeature = 0x04;
    constexpr std::uint64_t DriverFeatureSelect = 0x08;
    constexpr std::uint64_t DriverFeature = 0x0c;
    constexpr std::uint64_t MsixConfig = 0x10;
    constexpr std::uint64_t NumQueues = 0x12;
    constexpr std::uint64_t DeviceStatus = 0x14;
    constexpr std::uint64_t ConfigGeneration = 0x15;
    constexpr std::uint64_t QueueSelect = 0x16;
    constexpr std::uint64_t QueueSize = 0x18;
    constexpr std::uint64_t QueueMsixVector = 0x1a;
    constexpr std::uint64_t QueueEnable = 0x1c;
    constexpr std::uint64_t QueueNotifyOff = 0x1e;
    constexpr std::uint64_t QueueDesc = 0x20;
    constexpr std::uint64_t QueueDriver = 0x28;
    constexpr std::uint64_t QueueDevice = 0x30;
    constexpr std::uint64_t QueueReset = 0x3a; // VIRTIO_F_RING_RESET.

    // Common-config registers that mutate the selected queue's ring state and so
    // are guarded by that queue's lock instead of the transport lock.
    [[nodiscard]] bool isQueueRegister(std::uint64_t offset)
    {
        switch (offset) {
        case QueueSize:
        case QueueEnable:
        case QueueNotifyOff:
        case QueueReset:
        case QueueDesc:
        case QueueDesc + 4:
        case QueueDriver:
        case QueueDriver + 4:
        case QueueDevice:
        case QueueDevice + 4:
            return true;
        default:
            return false;
        }
    }

    // Common-config registers that touch interrupt-plane state.
    [[nodiscard]] bool isIrqRegister(std::uint64_t offset)
    {
        return offset == MsixConfig || offset == QueueMsixVector;
    }

    void putLe32(std::span<std::uint8_t> bytes, std::size_t offset, std::uint32_t value)
    {
        bytes[offset] = static_cast<std::uint8_t>(value);
        bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
        bytes[offset + 2] = static_cast<std::uint8_t>(value >> 16);
        bytes[offset + 3] = static_cast<std::uint8_t>(value >> 24);
    }

    std::array<std::uint8_t, 16> virtioPciCap(std::uint8_t cfgType, std::uint8_t barIndex, std::uint32_t offset, std::uint32_t length)
    {
        std::array<std::uint8_t, 16> capability {};
        capability[0] = 0x09; // Vendor-specific capability.
        capability[2] = static_cast<std::uint8_t>(capability.size());
        capability[3] = cfgType;
        capability[4] = barIndex;
        putLe32(capability, 8, offset);
        putLe32(capability, 12, length);
        return capability;
    }

    std::array<std::uint8_t, 20> virtioNotifyCap(std::uint8_t barIndex)
    {
        std::array<std::uint8_t, 20> capability {};
        auto base = virtioPciCap(2, barIndex, NotifyCapabilityOffset, 0x1000);
        std::copy(base.begin(), base.end(), capability.begin());
        capability[2] = static_cast<std::uint8_t>(capability.size());
        putLe32(capability, 16, NotifyCapabilityMultiplier);
        return capability;
    }

} // namespace

VirtioPciDevice::VirtioPciDevice(const VirtioPciDeviceConfig& config, std::span<std::uint8_t> guestRam,
    MsiController* msi, EventController* events)
    : m_guestRam(guestRam)
    , m_configSpace(PciVendorId, static_cast<std::uint16_t>(ModernDeviceIdBase + config.virtioDeviceId))
    , m_msi(msi)
    , m_deviceFeatures(config.deviceFeatures | VirtioFeature::ModernRing)
    , m_events(events)
{
    m_configSpace.setRevisionId(1);
    m_configSpace.setClass(config.classCode, config.subclass, config.programmingInterface);
    m_configSpace.setSubsystem(PciVendorId, static_cast<std::uint16_t>(0x40 + config.virtioDeviceId));
    m_configSpace.setBar(ModernBarIndex, PciBarType::Memory32, BarSize, *this);

    const auto commonCapability = virtioPciCap(1, ModernBarIndex, CommonCfgOffset, 0x1000);
    const auto notifyCapability = virtioNotifyCap(ModernBarIndex);
    const auto isrCapability = virtioPciCap(3, ModernBarIndex, IsrOffset, 0x1000);
    const auto deviceCapability = virtioPciCap(4, ModernBarIndex, DeviceCfgOffset, config.deviceConfigSize);
    m_configSpace.addCapability(commonCapability);
    m_configSpace.addCapability(notifyCapability);
    m_configSpace.addCapability(isrCapability);
    m_configSpace.addCapability(deviceCapability);

    // One MSI-X vector per virtqueue plus one for configuration-change events.
    m_msixTableSize = static_cast<std::uint16_t>(config.queueCount + 1);
    m_msixTable.assign(static_cast<std::size_t>(m_msixTableSize) * 16, 0);
    m_msixPba.assign(((static_cast<std::size_t>(m_msixTableSize) + 63) / 64) * 8, 0);
    m_queueVectors.assign(config.queueCount, NoMsixVector);
    m_configSpace.addMsixCapability(m_msixTableSize, ModernBarIndex, MsixTableOffset, MsixPbaOffset);

    m_queues.reserve(config.queueCount);
    m_queueLocks.reserve(config.queueCount);
    for (std::uint16_t i = 0; i < config.queueCount; ++i) {
        m_queues.emplace_back(guestRam, config.queueSize);
        m_queueLocks.push_back(std::make_unique<std::mutex>());
    }
}

std::uint32_t VirtioPciDevice::configRead(std::uint16_t offset, std::uint8_t size)
{
    std::lock_guard lock(m_transportMutex);
    return m_configSpace.read(offset, size);
}

void VirtioPciDevice::configWrite(std::uint16_t offset, std::uint8_t size, std::uint32_t value)
{
    std::lock_guard lock(m_transportMutex);
    const bool wasFunctionMasked = m_configSpace.msixFunctionMasked();
    m_configSpace.write(offset, size, value);
    refreshMsixState();

    // Clearing the MSI-X function mask must replay any interrupts that were
    // pended (in the PBA) while the whole function was masked.
    if (wasFunctionMasked && !m_configSpace.msixFunctionMasked()) {
        std::lock_guard irq(m_irqMutex);
        for (std::uint16_t vector = 0; vector < m_msixTableSize; ++vector)
            deliverPending(vector);
    }
}

PciBar VirtioPciDevice::bar(std::uint8_t index) const
{
    std::lock_guard lock(m_transportMutex);
    return m_configSpace.bar(index);
}

void VirtioPciDevice::setBarBase(std::uint8_t index, std::uint64_t base)
{
    std::lock_guard lock(m_transportMutex);
    m_configSpace.setBarBase(index, base);
    if (index == ModernBarIndex)
        m_modernBarBase = m_configSpace.bar(ModernBarIndex).base;
}

bool VirtioPciDevice::ioSpaceEnabled() const
{
    std::lock_guard lock(m_transportMutex);
    return m_configSpace.ioSpaceEnabled();
}

bool VirtioPciDevice::memorySpaceEnabled() const
{
    std::lock_guard lock(m_transportMutex);
    return m_configSpace.memorySpaceEnabled();
}

bool VirtioPciDevice::busMasterEnabled() const
{
    std::lock_guard lock(m_transportMutex);
    return m_configSpace.busMasterEnabled();
}

std::uint64_t VirtioPciDevice::mmioRead(std::uint64_t offset, std::uint8_t size)
{
    if (offset < NotifyOffset)
        return commonRead(offset - CommonCfgOffset, size);
    if (offset >= IsrOffset && offset < DeviceCfgOffset) {
        std::lock_guard irq(m_irqMutex);
        const std::uint8_t status = m_isrStatus;
        m_isrStatus = 0;
        return status;
    }
    if (offset >= MsixTableOffset && offset < MsixPbaOffset) {
        std::lock_guard irq(m_irqMutex);
        return msixTableRead(offset - MsixTableOffset, size);
    }
    if (offset >= MsixPbaOffset && offset < MsixPbaOffset + m_msixPba.size()) {
        std::lock_guard irq(m_irqMutex);
        return pbaRead(offset - MsixPbaOffset, size);
    }
    if (offset >= DeviceCfgOffset && offset < MsixTableOffset)
        return deviceConfigRead(offset - DeviceCfgOffset, size);
    return 0;
}

void VirtioPciDevice::mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    if (offset < NotifyOffset) {
        commonWrite(offset - CommonCfgOffset, size, value);
        return;
    }

    if (offset >= NotifyOffset && offset < IsrOffset) {
        // With VIRTIO_F_NOTIFICATION_DATA the driver packs (vqn, next_off,
        // next_wrap) into the notification; the low 16 bits are always the
        // virtqueue index. Processing happens off the transport lock so different
        // queues are serviced in parallel.
        const std::uint64_t notifySlot = offset - NotifyOffset;
        const bool slotAligned = (notifySlot % NotifyMultiplier) == 0;
        const std::uint16_t queueIndex = slotAligned && notifySlot / NotifyMultiplier < m_queues.size()
            ? static_cast<std::uint16_t>(notifySlot / NotifyMultiplier)
            : static_cast<std::uint16_t>(value & 0xffff);
        kickQueue(queueIndex);
        return;
    }

    if (offset >= MsixTableOffset && offset < MsixPbaOffset) {
        std::lock_guard irq(m_irqMutex);
        msixTableWrite(offset - MsixTableOffset, size, value);
        return;
    }

    if (offset >= DeviceCfgOffset && offset < MsixTableOffset)
        deviceConfigWrite(offset - DeviceCfgOffset, size, value);
}

void VirtioPciDevice::kickQueue(std::uint16_t queueIndex)
{
    if (queueIndex >= m_queues.size())
        return;
    beforeQueueKick(queueIndex);
    if (queueKickOffloaded(queueIndex))
        return;
    std::lock_guard queueLock(*m_queueLocks[queueIndex]);
    processQueue(queueIndex, m_queues[queueIndex]);
}

void VirtioPciDevice::deviceConfigWrite(std::uint64_t, std::uint8_t, std::uint64_t)
{
}

void VirtioPciDevice::resetDevice()
{
}

void VirtioPciDevice::resetQueue(std::uint16_t)
{
}

void VirtioPciDevice::beforeQueueKick(std::uint16_t)
{
}

bool VirtioPciDevice::queueKickOffloaded(std::uint16_t) const
{
    return false;
}

std::uint64_t VirtioPciDevice::queueNotifyAddress(std::uint16_t queueIndex) const
{
    return m_modernBarBase + NotifyOffset + static_cast<std::uint64_t>(queueIndex) * NotifyMultiplier;
}

std::unique_lock<std::mutex> VirtioPciDevice::lockSelectedQueue() const
{
    if (m_queueSelect < m_queueLocks.size())
        return std::unique_lock(*m_queueLocks[m_queueSelect]);
    return {};
}

std::uint64_t VirtioPciDevice::commonRead(std::uint64_t offset, std::uint8_t size) const
{
    std::lock_guard transport(m_transportMutex);
    std::unique_lock<std::mutex> queueLock;
    std::unique_lock<std::mutex> irqLock;
    if (isQueueRegister(offset))
        queueLock = lockSelectedQueue();
    else if (isIrqRegister(offset))
        irqLock = std::unique_lock(m_irqMutex);

    const VirtQueue* queue = selectedQueue();

    switch (offset) {
    case DeviceFeatureSelect:
        return m_deviceFeatureSelect;
    case DeviceFeature:
        // Feature words beyond bit 63 are unused; only selects 0 and 1 carry bits.
        switch (m_deviceFeatureSelect) {
        case 0:
            return static_cast<std::uint32_t>(m_deviceFeatures);
        case 1:
            return static_cast<std::uint32_t>(m_deviceFeatures >> 32);
        default:
            return 0;
        }
    case DriverFeatureSelect:
        return m_driverFeatureSelect;
    case DriverFeature:
        return m_driverFeatureSelect == 1 ? static_cast<std::uint32_t>(m_driverFeatures >> 32)
                                          : static_cast<std::uint32_t>(m_driverFeatures);
    case MsixConfig:
        return m_configVector;
    case NumQueues:
        return m_queues.size();
    case DeviceStatus:
        return m_deviceStatus;
    case ConfigGeneration:
        return m_configGeneration;
    case QueueSelect:
        return m_queueSelect;
    case QueueSize:
        return queue ? queue->size() : 0;
    case QueueMsixVector:
        return m_queueSelect < m_queueVectors.size() ? m_queueVectors[m_queueSelect] : NoMsixVector;
    case QueueEnable:
        return queue && queue->enabled() ? 1 : 0;
    case QueueNotifyOff:
        return queue ? m_queueSelect : 0;
    case QueueReset:
        // Reset completes synchronously, so the queue is never seen "resetting".
        return 0;
    case QueueDesc:
        return queue && size == 8 ? queue->descriptorArea()
            : queue               ? static_cast<std::uint32_t>(queue->descriptorArea())
                                  : 0;
    case QueueDesc + 4:
        return queue ? static_cast<std::uint32_t>(queue->descriptorArea() >> 32) : 0;
    case QueueDriver:
        return queue && size == 8 ? queue->driverArea()
            : queue               ? static_cast<std::uint32_t>(queue->driverArea())
                                  : 0;
    case QueueDriver + 4:
        return queue ? static_cast<std::uint32_t>(queue->driverArea() >> 32) : 0;
    case QueueDevice:
        return queue && size == 8 ? queue->deviceArea()
            : queue               ? static_cast<std::uint32_t>(queue->deviceArea())
                                  : 0;
    case QueueDevice + 4:
        return queue ? static_cast<std::uint32_t>(queue->deviceArea() >> 32) : 0;
    default:
        return 0;
    }
}

void VirtioPciDevice::commonWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    std::lock_guard transport(m_transportMutex);
    std::unique_lock<std::mutex> queueLock;
    std::unique_lock<std::mutex> irqLock;
    if (isQueueRegister(offset))
        queueLock = lockSelectedQueue();
    else if (isIrqRegister(offset))
        irqLock = std::unique_lock(m_irqMutex);

    VirtQueue* queue = selectedQueue();
    const auto low32 = static_cast<std::uint64_t>(static_cast<std::uint32_t>(value));

    switch (offset) {
    case DeviceFeatureSelect:
        m_deviceFeatureSelect = static_cast<std::uint32_t>(value);
        break;
    case DriverFeatureSelect:
        m_driverFeatureSelect = static_cast<std::uint32_t>(value);
        break;
    case DriverFeature:
        // Only selects 0 and 1 carry feature bits; the driver also writes the
        // (zero) high words, which must not clear the low features.
        if (m_driverFeatureSelect == 0)
            m_driverFeatures = (m_driverFeatures & ~0xffffffffull) | low32;
        else if (m_driverFeatureSelect == 1)
            m_driverFeatures = (m_driverFeatures & 0xffffffffull) | (low32 << 32);
        break;
    case DeviceStatus:
        m_deviceStatus = static_cast<std::uint8_t>(value);
        if (m_deviceStatus == 0)
            resetTransport();
        break;
    case MsixConfig:
        m_configVector = static_cast<std::uint16_t>(value);
        break;
    case QueueSelect:
        m_queueSelect = static_cast<std::uint16_t>(value);
        break;
    case QueueMsixVector:
        if (m_queueSelect < m_queueVectors.size())
            m_queueVectors[m_queueSelect] = static_cast<std::uint16_t>(value);
        break;
    case QueueSize:
        if (queue)
            queue->setSize(static_cast<std::uint16_t>(value));
        break;
    case QueueEnable:
        if (queue && (value & 1) != 0) {
            // The driver has finished negotiating features and programming the
            // ring, so latch the layout (split/packed) and ring features now.
            queue->configure(m_driverFeatures);
            queue->setEnabled(true);
        } else if (queue) {
            queue->setEnabled(false);
        }
        break;
    case QueueReset:
        // VIRTIO_F_RING_RESET: writing 1 resets just this queue. The driver then
        // reprograms and re-enables it.
        if (queue && (value & 1) != 0) {
            queue->reset();
            resetQueue(m_queueSelect);
        }
        break;
    case QueueDesc:
        if (queue)
            queue->setDescriptorArea(size == 8 ? value : (queue->descriptorArea() & 0xffffffff00000000ull) | low32);
        break;
    case QueueDesc + 4:
        if (queue)
            queue->setDescriptorArea((queue->descriptorArea() & 0xffffffffull) | (low32 << 32));
        break;
    case QueueDriver:
        if (queue)
            queue->setDriverArea(size == 8 ? value : (queue->driverArea() & 0xffffffff00000000ull) | low32);
        break;
    case QueueDriver + 4:
        if (queue)
            queue->setDriverArea((queue->driverArea() & 0xffffffffull) | (low32 << 32));
        break;
    case QueueDevice:
        if (queue)
            queue->setDeviceArea(size == 8 ? value : (queue->deviceArea() & 0xffffffff00000000ull) | low32);
        break;
    case QueueDevice + 4:
        if (queue)
            queue->setDeviceArea((queue->deviceArea() & 0xffffffffull) | (low32 << 32));
        break;
    default:
        break;
    }
}

VirtQueue* VirtioPciDevice::selectedQueue()
{
    if (m_queueSelect >= m_queues.size())
        return nullptr;
    return &m_queues[m_queueSelect];
}

const VirtQueue* VirtioPciDevice::selectedQueue() const
{
    if (m_queueSelect >= m_queues.size())
        return nullptr;
    return &m_queues[m_queueSelect];
}

void VirtioPciDevice::resetTransport()
{
    m_driverFeatures = 0;
    m_driverFeatureSelect = 0;
    m_deviceFeatureSelect = 0;
    m_queueSelect = 0;

    for (std::size_t i = 0; i < m_queues.size(); ++i) {
        std::lock_guard queueLock(*m_queueLocks[i]);
        m_queues[i].reset();
    }

    {
        std::lock_guard irq(m_irqMutex);
        m_isrStatus = 0;
        m_configVector = NoMsixVector;
        std::fill(m_queueVectors.begin(), m_queueVectors.end(), NoMsixVector);
    }

    resetDevice();
}

void VirtioPciDevice::refreshMsixState()
{
    m_msixEnabled.store(m_configSpace.msixEnabled(), std::memory_order_release);
    m_msixFunctionMasked.store(m_configSpace.msixFunctionMasked(), std::memory_order_release);
}

std::uint64_t VirtioPciDevice::msixTableRead(std::uint64_t offset, std::uint8_t size) const
{
    std::uint64_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint64_t byteOffset = offset + i;
        if (byteOffset < m_msixTable.size())
            value |= static_cast<std::uint64_t>(m_msixTable[byteOffset]) << (8 * i);
    }
    return value;
}

void VirtioPciDevice::msixTableWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint64_t byteOffset = offset + i;
        if (byteOffset < m_msixTable.size())
            m_msixTable[byteOffset] = static_cast<std::uint8_t>(value >> (8 * i));
    }

    // Unmasking a vector with a pending interrupt must deliver it immediately.
    if (size == 0)
        return;
    const std::uint16_t firstVector = static_cast<std::uint16_t>(offset / 16);
    const std::uint16_t lastVector = static_cast<std::uint16_t>((offset + size - 1) / 16);
    for (std::uint16_t vector = firstVector; vector <= lastVector && vector < m_msixTableSize; ++vector)
        deliverPending(vector);
}

std::uint64_t VirtioPciDevice::pbaRead(std::uint64_t offset, std::uint8_t size) const
{
    std::uint64_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint64_t byteOffset = offset + i;
        if (byteOffset < m_msixPba.size())
            value |= static_cast<std::uint64_t>(m_msixPba[byteOffset]) << (8 * i);
    }
    return value;
}

std::uint32_t VirtioPciDevice::msixEntryDword(std::uint16_t vector, std::uint8_t dword) const
{
    const std::size_t base = static_cast<std::size_t>(vector) * 16 + static_cast<std::size_t>(dword) * 4;
    std::uint32_t value = 0;
    for (std::uint8_t i = 0; i < 4; ++i)
        value |= static_cast<std::uint32_t>(m_msixTable[base + i]) << (8 * i);
    return value;
}

bool VirtioPciDevice::msixVectorMasked(std::uint16_t vector) const
{
    // Vector Control dword, bit 0 is the per-vector mask.
    return (msixEntryDword(vector, 3) & 0x1u) != 0;
}

void VirtioPciDevice::raiseQueueInterrupt(std::uint16_t queueIndex)
{
    if (queueIndex >= m_queues.size())
        return;

    // Called with the queue's lock held (from processQueue). The queue applies
    // EVENT_IDX / suppression and tells us whether the used entries added since the
    // last signal warrant an interrupt.
    if (!m_queues[queueIndex].shouldInterrupt())
        return;
    deliverQueueInterrupt(queueIndex);
}

void VirtioPciDevice::completeRequest(std::uint16_t queueIndex, const VirtQueueRequest& request, std::uint32_t length)
{
    if (queueIndex >= m_queues.size())
        return;

    std::lock_guard queueLock(*m_queueLocks[queueIndex]);
    m_queues[queueIndex].pushUsed(request, length);
    if (m_queues[queueIndex].shouldInterrupt())
        deliverQueueInterrupt(queueIndex);
}

void VirtioPciDevice::deliverQueueInterrupt(std::uint16_t queueIndex)
{
    // Hot completion path: decide (and pend, if masked) under the irq lock, but
    // issue the KVM_SIGNAL_MSI ioctl after releasing it, so completions on
    // different queues inject their interrupts in parallel instead of serialising.
    std::optional<MsiMessage> message;
    {
        std::lock_guard irq(m_irqMutex);
        m_isrStatus |= 0x1; // Queue interrupt bit, for the INTx/ISR fallback path.
        if (queueIndex < m_queueVectors.size())
            message = prepareInterrupt(m_queueVectors[queueIndex]);
    }
    if (message)
        m_msi->signalMsi(message->address, message->data);
}

std::optional<VirtioPciDevice::MsiMessage> VirtioPciDevice::prepareInterrupt(std::uint16_t vector)
{
    if (!m_msi || !m_msixEnabled.load(std::memory_order_acquire))
        return std::nullopt;
    if (vector == NoMsixVector || vector >= m_msixTableSize)
        return std::nullopt;

    if (m_msixFunctionMasked.load(std::memory_order_acquire) || msixVectorMasked(vector)) {
        const std::size_t byte = vector / 8;
        if (byte < m_msixPba.size())
            m_msixPba[byte] |= static_cast<std::uint8_t>(1u << (vector % 8));
        return std::nullopt;
    }

    const std::uint64_t address = msixEntryDword(vector, 0)
        | (static_cast<std::uint64_t>(msixEntryDword(vector, 1)) << 32);
    return MsiMessage { address, msixEntryDword(vector, 2) };
}

void VirtioPciDevice::deliverInterrupt(std::uint16_t vector)
{
    // Used by the rare unmask-replay path, which already holds m_irqMutex; the
    // signal is issued under the lock since it is not performance-critical.
    if (std::optional<MsiMessage> message = prepareInterrupt(vector))
        m_msi->signalMsi(message->address, message->data);
}

// Delivers a previously pended (PBA) interrupt for a vector that has just become
// deliverable, i.e. after a per-vector or function-level unmask. The irq lock is
// held by the caller.
void VirtioPciDevice::deliverPending(std::uint16_t vector)
{
    if (vector >= m_msixTableSize)
        return;
    if (!m_msixEnabled.load(std::memory_order_acquire) || m_msixFunctionMasked.load(std::memory_order_acquire)
        || msixVectorMasked(vector))
        return;

    const std::size_t byte = vector / 8;
    const std::uint8_t bit = static_cast<std::uint8_t>(1u << (vector % 8));
    if (byte < m_msixPba.size() && (m_msixPba[byte] & bit)) {
        m_msixPba[byte] &= static_cast<std::uint8_t>(~bit);
        deliverInterrupt(vector);
    }
}

std::optional<VirtioPciDevice::MsiMessage> VirtioPciDevice::queueMsiMessage(std::uint16_t queueIndex) const
{
    std::lock_guard irq(m_irqMutex);
    if (!m_msi || !m_msixEnabled.load(std::memory_order_acquire))
        return std::nullopt;
    if (queueIndex >= m_queueVectors.size())
        return std::nullopt;

    const std::uint16_t vector = m_queueVectors[queueIndex];
    if (vector == NoMsixVector || vector >= m_msixTableSize)
        return std::nullopt;
    if (m_msixFunctionMasked.load(std::memory_order_acquire) || msixVectorMasked(vector))
        return std::nullopt;

    const std::uint64_t address = msixEntryDword(vector, 0)
        | (static_cast<std::uint64_t>(msixEntryDword(vector, 1)) << 32);
    return MsiMessage { address, msixEntryDword(vector, 2) };
}

} // namespace tinyvmm
