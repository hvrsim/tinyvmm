#include "devices/virtio/VirtioPciDevice.h"

#include <algorithm>
#include <array>

namespace tinyvmm {

namespace {

    constexpr std::uint16_t ModernDeviceIdBase = 0x1040;
    constexpr std::uint64_t VirtioFVersion1 = std::uint64_t { 1 } << 32;
    constexpr std::uint16_t NoMsixVector = 0xffff;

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

    void putLe32(std::span<std::uint8_t> bytes, std::size_t offset, std::uint32_t value)
    {
        bytes[offset] = static_cast<std::uint8_t>(value);
        bytes[offset + 1] = static_cast<std::uint8_t>(value >> 8);
        bytes[offset + 2] = static_cast<std::uint8_t>(value >> 16);
        bytes[offset + 3] = static_cast<std::uint8_t>(value >> 24);
    }

    std::array<std::uint8_t, 16> virtioPciCap(std::uint8_t cfgType, std::uint32_t offset, std::uint32_t length)
    {
        std::array<std::uint8_t, 16> capability {};
        capability[0] = 0x09; // Vendor-specific capability.
        capability[2] = static_cast<std::uint8_t>(capability.size());
        capability[3] = cfgType;
        capability[4] = 0; // BAR 0.
        putLe32(capability, 8, offset);
        putLe32(capability, 12, length);
        return capability;
    }

    std::array<std::uint8_t, 20> virtioNotifyCap()
    {
        std::array<std::uint8_t, 20> capability {};
        auto base = virtioPciCap(2, 0x1000, 0x1000);
        std::copy(base.begin(), base.end(), capability.begin());
        capability[2] = static_cast<std::uint8_t>(capability.size());
        putLe32(capability, 16, 0); // notify_off_multiplier, one doorbell slot per queue.
        return capability;
    }

} // namespace

VirtioPciDevice::VirtioPciDevice(const VirtioPciDeviceConfig& config, std::span<std::uint8_t> guestRam)
    : m_configSpace(PciVendorId, static_cast<std::uint16_t>(ModernDeviceIdBase + config.virtioDeviceId))
    , m_deviceFeatures(config.deviceFeatures | VirtioFVersion1)
{
    m_configSpace.setRevisionId(1);
    m_configSpace.setClass(config.classCode, config.subclass, config.programmingInterface);
    m_configSpace.setSubsystem(PciVendorId, config.virtioDeviceId);
    m_configSpace.setBar(0, PciBarType::Memory64, BarSize, *this);

    const auto commonCapability = virtioPciCap(1, CommonCfgOffset, 0x1000);
    const auto notifyCapability = virtioNotifyCap();
    const auto isrCapability = virtioPciCap(3, IsrOffset, 0x1000);
    const auto deviceCapability = virtioPciCap(4, DeviceCfgOffset, config.deviceConfigSize);
    m_configSpace.addCapability(commonCapability);
    m_configSpace.addCapability(notifyCapability);
    m_configSpace.addCapability(isrCapability);
    m_configSpace.addCapability(deviceCapability);

    m_queues.reserve(config.queueCount);
    for (std::uint16_t i = 0; i < config.queueCount; ++i)
        m_queues.emplace_back(guestRam, config.queueSize);
}

std::uint32_t VirtioPciDevice::configRead(std::uint16_t offset, std::uint8_t size)
{
    return m_configSpace.read(offset, size);
}

void VirtioPciDevice::configWrite(std::uint16_t offset, std::uint8_t size, std::uint32_t value)
{
    m_configSpace.write(offset, size, value);
}

std::uint64_t VirtioPciDevice::mmioRead(std::uint64_t offset, std::uint8_t size)
{
    if (offset < NotifyOffset)
        return commonRead(offset - CommonCfgOffset, size);
    if (offset >= IsrOffset && offset < DeviceCfgOffset) {
        const std::uint8_t status = m_isrStatus;
        m_isrStatus = 0;
        return status;
    }
    if (offset >= DeviceCfgOffset)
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
        const auto queueIndex = static_cast<std::uint16_t>(value);
        if (queueIndex < m_queues.size())
            processQueue(queueIndex, m_queues[queueIndex]);
        return;
    }

    if (offset >= DeviceCfgOffset)
        deviceConfigWrite(offset - DeviceCfgOffset, size, value);
}

void VirtioPciDevice::deviceConfigWrite(std::uint64_t, std::uint8_t, std::uint64_t)
{
}

void VirtioPciDevice::resetDevice()
{
}

std::uint64_t VirtioPciDevice::commonRead(std::uint64_t offset, std::uint8_t size) const
{
    const VirtQueue* queue = selectedQueue();

    switch (offset) {
    case DeviceFeatureSelect:
        return m_deviceFeatureSelect;
    case DeviceFeature:
        return m_deviceFeatureSelect == 1 ? static_cast<std::uint32_t>(m_deviceFeatures >> 32)
                                          : static_cast<std::uint32_t>(m_deviceFeatures);
    case DriverFeatureSelect:
        return m_driverFeatureSelect;
    case DriverFeature:
        return m_driverFeatureSelect == 1 ? static_cast<std::uint32_t>(m_driverFeatures >> 32)
                                          : static_cast<std::uint32_t>(m_driverFeatures);
    case MsixConfig:
        return NoMsixVector;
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
        return NoMsixVector;
    case QueueEnable:
        return queue && queue->enabled() ? 1 : 0;
    case QueueNotifyOff:
        return queue ? queue->notifyOffset() : 0;
    case QueueDesc:
        return queue && size == 8 ? queue->descriptorTable()
            : queue               ? static_cast<std::uint32_t>(queue->descriptorTable())
                                  : 0;
    case QueueDesc + 4:
        return queue ? static_cast<std::uint32_t>(queue->descriptorTable() >> 32) : 0;
    case QueueDriver:
        return queue && size == 8 ? queue->availableRing()
            : queue               ? static_cast<std::uint32_t>(queue->availableRing())
                                  : 0;
    case QueueDriver + 4:
        return queue ? static_cast<std::uint32_t>(queue->availableRing() >> 32) : 0;
    case QueueDevice:
        return queue && size == 8 ? queue->usedRing()
            : queue               ? static_cast<std::uint32_t>(queue->usedRing())
                                  : 0;
    case QueueDevice + 4:
        return queue ? static_cast<std::uint32_t>(queue->usedRing() >> 32) : 0;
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
        if (m_driverFeatureSelect == 1)
            m_driverFeatures = (m_driverFeatures & 0xffffffffull) | (low32 << 32);
        else
            m_driverFeatures = (m_driverFeatures & ~0xffffffffull) | low32;
        break;
    case DeviceStatus:
        m_deviceStatus = static_cast<std::uint8_t>(value);
        if (m_deviceStatus == 0)
            resetTransport();
        break;
    case QueueSelect:
        m_queueSelect = static_cast<std::uint16_t>(value);
        break;
    case QueueSize:
        if (queue)
            queue->setSize(static_cast<std::uint16_t>(value));
        break;
    case QueueEnable:
        if (queue)
            queue->setEnabled((value & 1) != 0);
        break;
    case QueueDesc:
        if (queue)
            queue->setDescriptorTable(size == 8 ? value : (queue->descriptorTable() & 0xffffffff00000000ull) | low32);
        break;
    case QueueDesc + 4:
        if (queue)
            queue->setDescriptorTable((queue->descriptorTable() & 0xffffffffull) | (low32 << 32));
        break;
    case QueueDriver:
        if (queue)
            queue->setAvailableRing(size == 8 ? value : (queue->availableRing() & 0xffffffff00000000ull) | low32);
        break;
    case QueueDriver + 4:
        if (queue)
            queue->setAvailableRing((queue->availableRing() & 0xffffffffull) | (low32 << 32));
        break;
    case QueueDevice:
        if (queue)
            queue->setUsedRing(size == 8 ? value : (queue->usedRing() & 0xffffffff00000000ull) | low32);
        break;
    case QueueDevice + 4:
        if (queue)
            queue->setUsedRing((queue->usedRing() & 0xffffffffull) | (low32 << 32));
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
    for (auto& queue : m_queues)
        queue.reset();
    resetDevice();
}

} // namespace tinyvmm
