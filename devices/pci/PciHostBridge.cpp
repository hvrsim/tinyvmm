#include "devices/pci/PciHostBridge.h"

#include "core/MmioDevice.h"
#include "core/PciDevice.h"

#include <algorithm>
#include <mutex>
#include <stdexcept>

namespace tinyvmm {

namespace {
    constexpr std::uint32_t EnableBit = 0x80000000u;

    [[nodiscard]] std::uint32_t readBytes(std::uint32_t value, std::uint8_t byteOffset, std::uint8_t size)
    {
        return value >> (byteOffset * 8) & (size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1u));
    }

    void writeBytes(std::uint32_t& destination, std::uint8_t byteOffset, std::uint8_t size, std::uint32_t value)
    {
        const std::uint32_t mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1u) << (byteOffset * 8);
        destination = (destination & ~mask) | ((value << (byteOffset * 8)) & mask);
    }

    [[nodiscard]] constexpr std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment)
    {
        return (value + alignment - 1) & ~(alignment - 1);
    }

    [[nodiscard]] constexpr std::uint64_t allOnes(std::uint8_t size)
    {
        if (size >= 8)
            return ~std::uint64_t { 0 };
        return (std::uint64_t { 1 } << (size * 8)) - 1;
    }

    [[nodiscard]] constexpr bool isValidAccessSize(std::uint8_t size)
    {
        return size == 1 || size == 2 || size == 4 || size == 8;
    }

    [[nodiscard]] constexpr bool touchesBarConfig(std::uint16_t offset, std::uint8_t size)
    {
        constexpr std::uint16_t BarOffset = 0x10;
        constexpr std::uint16_t BarEnd = 0x28;
        const auto end = static_cast<std::uint32_t>(offset) + size;
        return offset < BarEnd && end > BarOffset;
    }
} // namespace

PciHostBridge::RootBridge::RootBridge()
    : m_config(0x8086, 0x0d57) // Cloud Hypervisor host bridge.
{
    m_config.setClass(0x06, 0x00, 0x00); // Base class 0x06 (bridge), host bridge.
}

std::uint32_t PciHostBridge::RootBridge::configRead(std::uint16_t offset, std::uint8_t size)
{
    return m_config.read(offset, size);
}

void PciHostBridge::RootBridge::configWrite(std::uint16_t offset, std::uint8_t size, std::uint32_t value)
{
    m_config.write(offset, size, value);
}

PciHostBridge::PciHostBridge()
    : m_functions(TotalFunctions)
    , m_barPageMap(BarPageCount)
{
    addDevice(0, 0, 0, m_rootBridge);
}

void PciHostBridge::addDevice(std::uint8_t bus, std::uint8_t device, std::uint8_t function, PciDevice& pciDevice)
{
    std::unique_lock lock(m_mutex);

    if (device >= DeviceCount || function >= FunctionsPerDevice)
        throw std::invalid_argument("invalid PCI bus/device/function");

    PciDevice*& slot = m_functions[functionIndex(bus, device, function)];
    if (slot)
        throw std::invalid_argument("duplicate PCI bus/device/function");

    assignBars(pciDevice);
    slot = &pciDevice;
    m_slots.push_back({ bus, device, function, &pciDevice });
    rebuildBarMappings();
}

PciDevice* PciHostBridge::deviceForAddress(std::uint32_t address) const
{
    if ((address & EnableBit) == 0)
        return nullptr;
    const std::uint8_t bus = (address >> 16) & 0xff;
    const std::uint8_t device = (address >> 11) & 0x1f;
    const std::uint8_t function = (address >> 8) & 0x07;
    return deviceForBdf(bus, device, function);
}

std::uint32_t PciHostBridge::ioRead(std::uint16_t port, std::uint8_t size)
{
    std::shared_lock lock(m_mutex);

    if (port >= ConfigAddressPort && port < ConfigDataPort)
        return readBytes(m_configAddress, static_cast<std::uint8_t>(port - ConfigAddressPort), size);

    PciDevice* device = deviceForAddress(m_configAddress);
    if (!device)
        return 0xffffffffu;

    const std::uint16_t offset = (m_configAddress & 0xfc) + (port - ConfigDataPort);
    return static_cast<std::uint32_t>(configRead(*device, offset, size));
}

void PciHostBridge::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    std::unique_lock lock(m_mutex);

    if (port >= ConfigAddressPort && port < ConfigDataPort) {
        writeBytes(m_configAddress, static_cast<std::uint8_t>(port - ConfigAddressPort), size, value);
        return;
    }

    PciDevice* device = deviceForAddress(m_configAddress);
    if (!device)
        return;

    const std::uint16_t offset = (m_configAddress & 0xfc) + (port - ConfigDataPort);
    configWrite(*device, offset, size, value);
    if (touchesBarConfig(offset, size))
        rebuildBarMappings();
}

std::uint64_t PciHostBridge::mmioRead(std::uint64_t offset, std::uint8_t size)
{
    std::optional<BarMapping> mapping;
    {
        std::shared_lock lock(m_mutex);
        mapping = barMappingForAddress(MmioWindowBase + offset);
    }
    if (!mapping)
        return ~std::uint64_t { 0 };
    return mapping->mmioDevice->mmioRead(MmioWindowBase + offset - mapping->base, size);
}

void PciHostBridge::mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    std::optional<BarMapping> mapping;
    {
        std::shared_lock lock(m_mutex);
        mapping = barMappingForAddress(MmioWindowBase + offset);
    }
    if (!mapping)
        return;
    mapping->mmioDevice->mmioWrite(MmioWindowBase + offset - mapping->base, size, value);
}

std::uint64_t PciHostBridge::ecamRead(std::uint64_t offset, std::uint8_t size)
{
    std::shared_lock lock(m_mutex);

    if (!isValidAccessSize(size) || offset > EcamWindowSize || size > EcamWindowSize - offset)
        return allOnes(size);

    const auto bus = static_cast<std::uint8_t>(offset / EcamBusSize);
    const auto device = static_cast<std::uint8_t>((offset / EcamDeviceSize) & 0x1f);
    const auto function = static_cast<std::uint8_t>((offset / EcamFunctionSize) & 0x07);
    const auto configOffset = static_cast<std::uint16_t>(offset & (EcamFunctionSize - 1));
    if (configOffset + size > EcamFunctionSize)
        return allOnes(size);

    PciDevice* pciDevice = deviceForBdf(bus, device, function);
    if (!pciDevice)
        return allOnes(size);
    return configRead(*pciDevice, configOffset, size);
}

void PciHostBridge::ecamWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    std::unique_lock lock(m_mutex);

    if (!isValidAccessSize(size) || offset > EcamWindowSize || size > EcamWindowSize - offset)
        return;

    const auto bus = static_cast<std::uint8_t>(offset / EcamBusSize);
    const auto device = static_cast<std::uint8_t>((offset / EcamDeviceSize) & 0x1f);
    const auto function = static_cast<std::uint8_t>((offset / EcamFunctionSize) & 0x07);
    const auto configOffset = static_cast<std::uint16_t>(offset & (EcamFunctionSize - 1));
    if (configOffset + size > EcamFunctionSize)
        return;

    PciDevice* pciDevice = deviceForBdf(bus, device, function);
    if (!pciDevice)
        return;

    configWrite(*pciDevice, configOffset, size, value);
    if (touchesBarConfig(configOffset, size))
        rebuildBarMappings();
}

std::size_t PciHostBridge::functionIndex(std::uint8_t bus, std::uint8_t device, std::uint8_t function)
{
    return (static_cast<std::size_t>(bus) * DeviceCount + device) * FunctionsPerDevice + function;
}

PciDevice* PciHostBridge::deviceForBdf(std::uint8_t bus, std::uint8_t device, std::uint8_t function) const
{
    return m_functions[functionIndex(bus, device, function)];
}

std::optional<PciHostBridge::BarMapping> PciHostBridge::barMappingForAddress(std::uint64_t address) const
{
    if (address < MmioWindowBase || address >= MmioWindowBase + MmioWindowSize)
        return std::nullopt;

    const std::size_t pageIndex = static_cast<std::size_t>((address - MmioWindowBase) / BarPageSize);
    const BarMapping& mapping = m_barPageMap[pageIndex];
    if (!mapping.mmioDevice || !mapping.pciDevice->memorySpaceEnabled())
        return std::nullopt;
    if (address < mapping.base || address >= mapping.base + mapping.size)
        return std::nullopt;
    return mapping;
}

void PciHostBridge::assignBars(PciDevice& pciDevice)
{
    for (std::uint8_t index = 0; index < pciDevice.barCount(); ++index) {
        const std::uint8_t barIndex = index;
        const PciBar bar = pciDevice.bar(index);
        if (bar.type == PciBarType::Memory64)
            ++index;
        if ((bar.type != PciBarType::Memory32 && bar.type != PciBarType::Memory64) || bar.size == 0 || bar.base != 0)
            continue;
        pciDevice.setBarBase(barIndex, allocateBar(bar.size));
    }
}

void PciHostBridge::rebuildBarMappings()
{
    std::fill(m_barPageMap.begin(), m_barPageMap.end(), BarMapping {});

    for (const Slot& slot : m_slots) {
        PciDevice& pciDevice = *slot.pciDevice;
        for (std::uint8_t index = 0; index < pciDevice.barCount(); ++index) {
            const PciBar bar = pciDevice.bar(index);
            if (bar.type == PciBarType::Memory64)
                ++index;
            if ((bar.type != PciBarType::Memory32 && bar.type != PciBarType::Memory64) || !bar.device || bar.size == 0)
                continue;

            const std::uint64_t first = std::max(bar.base, MmioWindowBase);
            const std::uint64_t last = std::min(bar.base + bar.size, MmioWindowBase + MmioWindowSize);
            if (first >= last)
                continue;

            const std::size_t firstPage = static_cast<std::size_t>((first - MmioWindowBase) / BarPageSize);
            const std::size_t lastPage = static_cast<std::size_t>((last - 1 - MmioWindowBase) / BarPageSize);
            for (std::size_t page = firstPage; page <= lastPage; ++page)
                m_barPageMap[page] = { &pciDevice, bar.device, bar.base, bar.size };
        }
    }
}

std::uint64_t PciHostBridge::allocateBar(std::uint64_t size)
{
    const std::uint64_t base = alignUp(m_nextMmioBase, size);
    if (base < MmioWindowBase || base + size > MmioWindowBase + MmioWindowSize)
        throw std::runtime_error("PCI MMIO aperture is exhausted");

    m_nextMmioBase = base + size;
    return base;
}

std::uint64_t PciHostBridge::configRead(PciDevice& pciDevice, std::uint16_t offset, std::uint8_t size) const
{
    std::uint64_t value = 0;
    std::uint8_t shift = 0;
    while (size > 0) {
        const std::uint8_t chunk = std::min<std::uint8_t>(size, 4);
        value |= static_cast<std::uint64_t>(pciDevice.configRead(offset, chunk)) << shift;
        offset = static_cast<std::uint16_t>(offset + chunk);
        size = static_cast<std::uint8_t>(size - chunk);
        shift = static_cast<std::uint8_t>(shift + chunk * 8);
    }
    return value;
}

void PciHostBridge::configWrite(PciDevice& pciDevice, std::uint16_t offset, std::uint8_t size, std::uint64_t value)
{
    std::uint8_t shift = 0;
    while (size > 0) {
        const std::uint8_t chunk = std::min<std::uint8_t>(size, 4);
        pciDevice.configWrite(offset, chunk, static_cast<std::uint32_t>(value >> shift));
        offset = static_cast<std::uint16_t>(offset + chunk);
        size = static_cast<std::uint8_t>(size - chunk);
        shift = static_cast<std::uint8_t>(shift + chunk * 8);
    }
}

PciEcamWindow::PciEcamWindow(PciHostBridge& hostBridge)
    : m_hostBridge(hostBridge)
{
}

std::uint64_t PciEcamWindow::mmioRead(std::uint64_t offset, std::uint8_t size)
{
    return m_hostBridge.ecamRead(offset, size);
}

void PciEcamWindow::mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    m_hostBridge.ecamWrite(offset, size, value);
}

} // namespace tinyvmm
