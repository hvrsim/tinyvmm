#include "devices/virtio/VirtioBlk.h"

#include "core/Logging.h"

#include <cstring>
#include <vector>

namespace tinyvmm {

namespace {

constexpr std::uint8_t SectorShift = 9; // 512 bytes.
constexpr std::uint32_t SectorSize = 512;

// Common-config register offsets (virtio 1.0 spec, virtio_pci_common_cfg).
constexpr std::uint64_t DeviceFeatureSelect = 0x00;
constexpr std::uint64_t DeviceFeature = 0x04;
constexpr std::uint64_t DriverFeatureSelect = 0x08;
constexpr std::uint64_t DriverFeature = 0x0c;
constexpr std::uint64_t NumQueues = 0x12;
constexpr std::uint64_t DeviceStatus = 0x14;
constexpr std::uint64_t QueueSelect = 0x16;
constexpr std::uint64_t QueueSizeOffset = 0x18;
constexpr std::uint64_t QueueEnable = 0x1c;
constexpr std::uint64_t QueueNotifyOff = 0x1e;
constexpr std::uint64_t QueueDescLow = 0x20;
constexpr std::uint64_t QueueAvailLow = 0x28;
constexpr std::uint64_t QueueUsedLow = 0x30;

// BAR0 sub-region offsets.
constexpr std::uint64_t CommonCfgOffset = 0x0000;
constexpr std::uint64_t NotifyOffset = 0x1000;
constexpr std::uint64_t IsrOffset = 0x2000;
constexpr std::uint64_t DeviceCfgOffset = 0x3000;

// virtio feature / status / descriptor flags.
constexpr std::uint64_t VirtioFVersion1 = std::uint64_t { 1 } << 32;
constexpr std::uint16_t VirtqDescFlagNext = 1;
constexpr std::uint16_t VirtqDescFlagWrite = 2;
constexpr std::uint32_t BlkTypeIn = 0; // Read.
constexpr std::uint32_t BlkTypeOut = 1; // Write.

void putLe16(std::array<std::uint8_t, 256>& config, std::size_t offset, std::uint16_t value)
{
    config[offset] = value & 0xff;
    config[offset + 1] = (value >> 8) & 0xff;
}

void putLe32(std::array<std::uint8_t, 256>& config, std::size_t offset, std::uint32_t value)
{
    for (int i = 0; i < 4; ++i)
        config[offset + i] = (value >> (8 * i)) & 0xff;
}

} // namespace

VirtioBlk::VirtioBlk(std::string_view diskPath, std::span<std::uint8_t> guestRam)
    : m_guestRam(guestRam)
    , m_disk(std::string(diskPath), std::ios::in | std::ios::out | std::ios::binary)
{
    if (!m_disk)
        throw std::runtime_error("cannot open disk image: " + std::string(diskPath));

    m_disk.seekg(0, std::ios::end);
    m_capacitySectors = static_cast<std::uint64_t>(m_disk.tellg()) >> SectorShift;
    m_disk.seekg(0, std::ios::beg);

    // PCI configuration header.
    putLe16(m_config, 0x00, PciVendorId);
    putLe16(m_config, 0x02, PciDeviceId);
    putLe16(m_config, 0x06, 0x0010); // Status: capabilities list present.
    putLe32(m_config, 0x08, 0x01000000); // Class code: mass storage controller.
    putLe16(m_config, 0x2c, PciVendorId); // Subsystem vendor.
    putLe16(m_config, 0x2e, 0x0002); // Subsystem id: block device.
    m_config[0x34] = 0x40; // Capabilities pointer.

    // A 64-bit memory BAR0, pre-assigned so the firmware skips allocation.
    m_bar0 = static_cast<std::uint32_t>(BarBase & 0xffffc000) | 0x4;
    m_bar1 = 0;

    // virtio PCI capabilities (struct virtio_pci_cap) as a linked list. Each cap:
    // cap_vndr(0x09), cap_next, cap_len, cfg_type, bar, pad[3], offset, length.
    auto putCap = [this](std::size_t at, std::uint8_t next, std::uint8_t len,
                      std::uint8_t cfgType, std::uint32_t offset, std::uint32_t length) {
        m_config[at] = 0x09;
        m_config[at + 1] = next;
        m_config[at + 2] = len;
        m_config[at + 3] = cfgType;
        m_config[at + 4] = 0; // BAR 0.
        putLe32(m_config, at + 8, offset);
        putLe32(m_config, at + 12, length);
    };
    putCap(0x40, 0x50, 0x10, 1, CommonCfgOffset, 0x1000); // Common config.
    putCap(0x50, 0x64, 0x14, 2, NotifyOffset, 0x1000); // Notify config.
    putLe32(m_config, 0x60, 0); // notify_off_multiplier = 0 (single notify slot).
    putCap(0x64, 0x74, 0x10, 3, IsrOffset, 0x1000); // ISR config.
    putCap(0x74, 0x00, 0x10, 4, DeviceCfgOffset, 0x1000); // Device config.

    logInfo("virtio-blk: {} ({} sectors)", diskPath, m_capacitySectors);
}

template<typename T>
T VirtioBlk::ramRead(std::uint64_t address) const
{
    T value {};
    if (address + sizeof(T) <= m_guestRam.size())
        std::memcpy(&value, m_guestRam.data() + address, sizeof(T));
    return value;
}

template<typename T>
void VirtioBlk::ramWrite(std::uint64_t address, T value)
{
    if (address + sizeof(T) <= m_guestRam.size())
        std::memcpy(m_guestRam.data() + address, &value, sizeof(T));
}

std::uint32_t VirtioBlk::configRead(std::uint16_t offset, std::uint8_t size)
{
    if (offset == 0x10)
        return m_bar0;
    if (offset == 0x14)
        return m_bar1;
    if (offset >= 0x18 && offset <= 0x24)
        return 0; // Unused BARs.

    std::uint32_t value = 0;
    for (std::uint8_t i = 0; i < size && (offset + i) < m_config.size(); ++i)
        value |= static_cast<std::uint32_t>(m_config[offset + i]) << (8 * i);
    return value;
}

void VirtioBlk::configWrite(std::uint16_t offset, std::uint8_t, std::uint32_t value)
{
    switch (offset) {
    case 0x04: // Command register (low 16 bits).
        putLe16(m_config, 0x04, static_cast<std::uint16_t>(value));
        break;
    case 0x10: // BAR0: only the high address bits are writable.
        m_bar0 = (value & 0xffffc000) | 0x4;
        break;
    case 0x14: // BAR0 high dword.
        m_bar1 = value;
        break;
    default:
        break;
    }
}

std::uint64_t VirtioBlk::commonRead(std::uint64_t offset, std::uint8_t) const
{
    switch (offset) {
    case DeviceFeatureSelect:
        return m_deviceFeatureSelect;
    case DeviceFeature:
        return m_deviceFeatureSelect == 1 ? static_cast<std::uint32_t>(VirtioFVersion1 >> 32) : 0;
    case DriverFeatureSelect:
        return m_driverFeatureSelect;
    case DriverFeature:
        return m_driverFeatureSelect == 1 ? static_cast<std::uint32_t>(m_driverFeatures >> 32)
                                          : static_cast<std::uint32_t>(m_driverFeatures);
    case NumQueues:
        return 1;
    case DeviceStatus:
        return m_deviceStatus;
    case QueueSelect:
        return m_queueSelect;
    case QueueSizeOffset:
        return m_queueSizeReg;
    case QueueEnable:
        return m_queueEnable;
    case QueueNotifyOff:
        return 0;
    case QueueDescLow:
        return static_cast<std::uint32_t>(m_queueDesc);
    case QueueDescLow + 4:
        return static_cast<std::uint32_t>(m_queueDesc >> 32);
    case QueueAvailLow:
        return static_cast<std::uint32_t>(m_queueAvail);
    case QueueAvailLow + 4:
        return static_cast<std::uint32_t>(m_queueAvail >> 32);
    case QueueUsedLow:
        return static_cast<std::uint32_t>(m_queueUsed);
    case QueueUsedLow + 4:
        return static_cast<std::uint32_t>(m_queueUsed >> 32);
    default:
        return 0;
    }
}

void VirtioBlk::commonWrite(std::uint64_t offset, std::uint8_t, std::uint64_t value)
{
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
            m_lastAvailIdx = 0; // Device reset.
        break;
    case QueueSelect:
        m_queueSelect = static_cast<std::uint16_t>(value);
        break;
    case QueueSizeOffset:
        m_queueSizeReg = static_cast<std::uint16_t>(value);
        break;
    case QueueEnable:
        m_queueEnable = static_cast<std::uint16_t>(value);
        break;
    case QueueDescLow:
        m_queueDesc = (m_queueDesc & ~0xffffffffull) | low32;
        break;
    case QueueDescLow + 4:
        m_queueDesc = (m_queueDesc & 0xffffffffull) | (low32 << 32);
        break;
    case QueueAvailLow:
        m_queueAvail = (m_queueAvail & ~0xffffffffull) | low32;
        break;
    case QueueAvailLow + 4:
        m_queueAvail = (m_queueAvail & 0xffffffffull) | (low32 << 32);
        break;
    case QueueUsedLow:
        m_queueUsed = (m_queueUsed & ~0xffffffffull) | low32;
        break;
    case QueueUsedLow + 4:
        m_queueUsed = (m_queueUsed & 0xffffffffull) | (low32 << 32);
        break;
    default:
        break;
    }
}

std::uint64_t VirtioBlk::mmioRead(std::uint64_t offset, std::uint8_t size)
{
    if (offset < NotifyOffset)
        return commonRead(offset - CommonCfgOffset, size);
    if (offset >= DeviceCfgOffset) {
        // Device config: 64-bit capacity (in sectors) at offset 0.
        const std::uint64_t deviceOffset = offset - DeviceCfgOffset;
        if (deviceOffset == 0)
            return static_cast<std::uint32_t>(m_capacitySectors);
        if (deviceOffset == 4)
            return static_cast<std::uint32_t>(m_capacitySectors >> 32);
        return 0;
    }
    return 0; // Notify (write-only) and ISR (no pending interrupt) read as zero.
}

void VirtioBlk::mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    if (offset < NotifyOffset) {
        commonWrite(offset - CommonCfgOffset, size, value);
        return;
    }
    if (offset >= NotifyOffset && offset < IsrOffset) {
        processQueue();
        return;
    }
    // ISR and device-config writes are ignored.
}

void VirtioBlk::readSectors(std::uint64_t sector, std::uint64_t guestAddress, std::uint32_t length)
{
    std::vector<char> buffer(length, 0);
    m_disk.clear();
    m_disk.seekg(static_cast<std::streamoff>(sector) * SectorSize, std::ios::beg);
    m_disk.read(buffer.data(), length); // Short reads leave the tail zero-filled.
    if (guestAddress + length <= m_guestRam.size())
        std::memcpy(m_guestRam.data() + guestAddress, buffer.data(), length);
}

void VirtioBlk::writeSectors(std::uint64_t sector, std::uint64_t guestAddress, std::uint32_t length)
{
    if (guestAddress + length > m_guestRam.size())
        return;
    m_disk.clear();
    m_disk.seekp(static_cast<std::streamoff>(sector) * SectorSize, std::ios::beg);
    m_disk.write(reinterpret_cast<const char*>(m_guestRam.data() + guestAddress), length);
    m_disk.flush();
}

// Processes every pending request on queue 0. Each request is a descriptor
// chain: a 16-byte header (type + sector), one or more data buffers, and a
// 1-byte status footer.
void VirtioBlk::processQueue()
{
    if (!m_queueEnable || m_queueDesc == 0)
        return;

    const std::uint16_t availIdx = ramRead<std::uint16_t>(m_queueAvail + 2);
    while (m_lastAvailIdx != availIdx) {
        const std::uint16_t ringSlot = m_lastAvailIdx % m_queueSizeReg;
        const std::uint16_t head = ramRead<std::uint16_t>(m_queueAvail + 4 + ringSlot * 2);

        struct Descriptor {
            std::uint64_t addr;
            std::uint32_t len;
            std::uint16_t flags;
        };
        std::vector<Descriptor> chain;
        std::uint16_t index = head;
        for (std::uint16_t guard = 0; guard <= m_queueSizeReg; ++guard) {
            const std::uint64_t base = m_queueDesc + static_cast<std::uint64_t>(index) * 16;
            Descriptor descriptor {
                ramRead<std::uint64_t>(base),
                ramRead<std::uint32_t>(base + 8),
                ramRead<std::uint16_t>(base + 12),
            };
            const std::uint16_t next = ramRead<std::uint16_t>(base + 14);
            chain.push_back(descriptor);
            if (!(descriptor.flags & VirtqDescFlagNext))
                break;
            index = next;
        }

        std::uint32_t written = 0;
        if (chain.size() >= 2) {
            const std::uint32_t type = ramRead<std::uint32_t>(chain.front().addr);
            std::uint64_t sector = ramRead<std::uint64_t>(chain.front().addr + 8);
            const std::uint64_t statusAddress = chain.back().addr;

            for (std::size_t i = 1; i + 1 < chain.size(); ++i) {
                const Descriptor& data = chain[i];
                if (type == BlkTypeIn) {
                    readSectors(sector, data.addr, data.len);
                    written += data.len;
                } else if (type == BlkTypeOut) {
                    writeSectors(sector, data.addr, data.len);
                }
                sector += data.len >> SectorShift;
            }

            ramWrite<std::uint8_t>(statusAddress, 0); // VIRTIO_BLK_S_OK.
            written += 1;
        }

        const std::uint16_t usedIdx = ramRead<std::uint16_t>(m_queueUsed + 2);
        const std::uint16_t usedSlot = usedIdx % m_queueSizeReg;
        const std::uint64_t usedElement = m_queueUsed + 4 + static_cast<std::uint64_t>(usedSlot) * 8;
        ramWrite<std::uint32_t>(usedElement, head);
        ramWrite<std::uint32_t>(usedElement + 4, written);
        ramWrite<std::uint16_t>(m_queueUsed + 2, static_cast<std::uint16_t>(usedIdx + 1));

        ++m_lastAvailIdx;
    }
}

} // namespace tinyvmm
