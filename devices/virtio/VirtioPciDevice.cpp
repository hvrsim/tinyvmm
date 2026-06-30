#include "devices/virtio/VirtioPciDevice.h"

#include "core/MsiController.h"
#include "devices/virtio/VirtioFeatures.h"

#include <algorithm>
#include <array>

namespace tinyvmm {

namespace {

    constexpr std::uint16_t ModernDeviceIdBase = 0x1040;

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
        auto base = virtioPciCap(2, barIndex, 0x1000, 0x1000);
        std::copy(base.begin(), base.end(), capability.begin());
        capability[2] = static_cast<std::uint8_t>(capability.size());
        putLe32(capability, 16, 0); // notify_off_multiplier, one doorbell slot per queue.
        return capability;
    }

} // namespace

VirtioPciDevice::VirtioPciDevice(const VirtioPciDeviceConfig& config, std::span<std::uint8_t> guestRam, MsiController* msi)
    : m_configSpace(PciVendorId, static_cast<std::uint16_t>(ModernDeviceIdBase + config.virtioDeviceId))
    , m_msi(msi)
    , m_deviceFeatures(config.deviceFeatures | VirtioFeature::ModernRing)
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
    for (std::uint16_t i = 0; i < config.queueCount; ++i)
        m_queues.emplace_back(guestRam, config.queueSize);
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

    // Clearing the MSI-X function mask must replay any interrupts that were
    // pended (in the PBA) while the whole function was masked.
    if (wasFunctionMasked && !m_configSpace.msixFunctionMasked()) {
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
    std::lock_guard lock(m_transportMutex);
    if (offset < NotifyOffset)
        return commonRead(offset - CommonCfgOffset, size);
    if (offset >= IsrOffset && offset < DeviceCfgOffset) {
        const std::uint8_t status = m_isrStatus;
        m_isrStatus = 0;
        return status;
    }
    if (offset >= MsixTableOffset && offset < MsixPbaOffset)
        return msixTableRead(offset - MsixTableOffset, size);
    if (offset >= MsixPbaOffset && offset < MsixPbaOffset + m_msixPba.size())
        return pbaRead(offset - MsixPbaOffset, size);
    if (offset >= DeviceCfgOffset && offset < MsixTableOffset)
        return deviceConfigRead(offset - DeviceCfgOffset, size);
    return 0;
}

void VirtioPciDevice::mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    std::lock_guard lock(m_transportMutex);
    if (offset < NotifyOffset) {
        commonWrite(offset - CommonCfgOffset, size, value);
        return;
    }

    if (offset >= NotifyOffset && offset < IsrOffset) {
        // With VIRTIO_F_NOTIFICATION_DATA the driver packs (vqn, next_off,
        // next_wrap) into the notification; the low 16 bits are always the
        // virtqueue index. The device signals completion itself, so no
        // unconditional interrupt is raised here.
        const auto queueIndex = static_cast<std::uint16_t>(value & 0xffff);
        if (queueIndex < m_queues.size())
            processQueue(queueIndex, m_queues[queueIndex]);
        return;
    }

    if (offset >= MsixTableOffset && offset < MsixPbaOffset) {
        msixTableWrite(offset - MsixTableOffset, size, value);
        return;
    }

    if (offset >= DeviceCfgOffset && offset < MsixTableOffset)
        deviceConfigWrite(offset - DeviceCfgOffset, size, value);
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

std::uint64_t VirtioPciDevice::commonRead(std::uint64_t offset, std::uint8_t size) const
{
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
        return queue ? queue->notifyOffset() : 0;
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
    m_isrStatus = 0;
    m_configVector = NoMsixVector;
    std::fill(m_queueVectors.begin(), m_queueVectors.end(), NoMsixVector);
    for (auto& queue : m_queues)
        queue.reset();
    resetDevice();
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

    // The queue applies EVENT_IDX / suppression and tells us whether the used
    // entries added since the last signal actually warrant an interrupt, so this
    // can be called unconditionally after processing a queue.
    if (!m_queues[queueIndex].shouldInterrupt())
        return;

    m_isrStatus |= 0x1; // Queue interrupt bit, for the INTx/ISR fallback path.
    if (queueIndex < m_queueVectors.size())
        deliverInterrupt(m_queueVectors[queueIndex]);
}

void VirtioPciDevice::deliverInterrupt(std::uint16_t vector)
{
    if (!m_msi || !m_configSpace.msixEnabled())
        return;
    if (vector == NoMsixVector || vector >= m_msixTableSize)
        return;

    if (m_configSpace.msixFunctionMasked() || msixVectorMasked(vector)) {
        const std::size_t byte = vector / 8;
        if (byte < m_msixPba.size())
            m_msixPba[byte] |= static_cast<std::uint8_t>(1u << (vector % 8));
        return;
    }

    const std::uint64_t address = msixEntryDword(vector, 0)
        | (static_cast<std::uint64_t>(msixEntryDword(vector, 1)) << 32);
    m_msi->signalMsi(address, msixEntryDword(vector, 2));
}

// Delivers a previously pended (PBA) interrupt for a vector that has just become
// deliverable, i.e. after a per-vector or function-level unmask.
void VirtioPciDevice::deliverPending(std::uint16_t vector)
{
    if (vector >= m_msixTableSize)
        return;
    if (!m_configSpace.msixEnabled() || m_configSpace.msixFunctionMasked() || msixVectorMasked(vector))
        return;

    const std::size_t byte = vector / 8;
    const std::uint8_t bit = static_cast<std::uint8_t>(1u << (vector % 8));
    if (byte < m_msixPba.size() && (m_msixPba[byte] & bit)) {
        m_msixPba[byte] &= static_cast<std::uint8_t>(~bit);
        deliverInterrupt(vector);
    }
}

} // namespace tinyvmm
