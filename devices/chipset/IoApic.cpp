#include "devices/chipset/IoApic.h"

#include "platform/InterruptController.h"

#include <algorithm>

namespace tinyvmm {

namespace {

    constexpr std::uint64_t IoRegisterSelect = 0x00;
    constexpr std::uint64_t IoWindow = 0x10;
    constexpr std::uint64_t IoWindowSize = 0x04;
    constexpr std::uint8_t IoApicIdRegister = 0x00;
    constexpr std::uint8_t IoApicVersionRegister = 0x01;
    constexpr std::uint8_t RedirectionBaseRegister = 0x10;
    constexpr std::uint32_t IoApicVersion = 0x11;

    constexpr std::uint64_t VectorMask = 0xff;
    constexpr std::uint64_t DeliveryModeMask = 0x700;
    constexpr std::uint64_t DestinationModeLogical = 1ull << 11;
    constexpr std::uint64_t RemoteIrr = 1ull << 14;
    constexpr std::uint64_t TriggerModeLevel = 1ull << 15;
    constexpr std::uint64_t InterruptMasked = 1ull << 16;

    [[nodiscard]] std::uint64_t accessMask(std::uint8_t size)
    {
        if (size >= sizeof(std::uint32_t))
            return 0xffffffffu;
        return (1ull << (size * 8)) - 1;
    }

    [[nodiscard]] std::uint64_t readSized(std::uint32_t value, std::uint8_t byteOffset, std::uint8_t size)
    {
        return (value >> (byteOffset * 8)) & accessMask(size);
    }

    void writeSized(std::uint32_t& destination, std::uint8_t byteOffset, std::uint8_t size, std::uint64_t value)
    {
        const std::uint32_t mask = static_cast<std::uint32_t>(accessMask(size) << (byteOffset * 8));
        destination = (destination & ~mask) | (static_cast<std::uint32_t>(value << (byteOffset * 8)) & mask);
    }

    [[nodiscard]] bool redirectionRegister(std::uint8_t index)
    {
        return index >= RedirectionBaseRegister
            && index < RedirectionBaseRegister + IoApic::PinCount * 2;
    }

} // namespace

IoApic::IoApic(MsiController* msi)
    : m_msi(msi)
{
}

std::uint64_t IoApic::mmioRead(std::uint64_t offset, std::uint8_t size)
{
    std::lock_guard lock(m_mutex);
    if (offset >= IoRegisterSelect && offset < IoRegisterSelect + sizeof(std::uint32_t)) {
        const std::uint8_t byteOffset = static_cast<std::uint8_t>(offset - IoRegisterSelect);
        return readSized(m_selectedRegister, byteOffset, size);
    }
    if (offset >= IoWindow && offset < IoWindow + IoWindowSize) {
        const std::uint8_t byteOffset = static_cast<std::uint8_t>(offset - IoWindow);
        return readSized(readRegister(m_selectedRegister), byteOffset, size);
    }
    return 0;
}

void IoApic::mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value)
{
    std::lock_guard lock(m_mutex);
    if (offset >= IoRegisterSelect && offset < IoRegisterSelect + sizeof(std::uint32_t)) {
        std::uint32_t selected = m_selectedRegister;
        writeSized(selected, static_cast<std::uint8_t>(offset - IoRegisterSelect), size, value);
        m_selectedRegister = static_cast<std::uint8_t>(selected);
        return;
    }

    if (offset >= IoWindow && offset < IoWindow + IoWindowSize) {
        std::uint32_t current = readRegister(m_selectedRegister);
        writeSized(current, static_cast<std::uint8_t>(offset - IoWindow), size, value);
        writeRegister(m_selectedRegister, current);
    }
}

std::uint32_t IoApic::readRegister(std::uint8_t index) const
{
    if (index == IoApicIdRegister)
        return 0;
    if (index == IoApicVersionRegister)
        return IoApicVersion | ((PinCount - 1) << 16);
    if (!redirectionRegister(index))
        return 0;

    const std::uint8_t pin = static_cast<std::uint8_t>((index - RedirectionBaseRegister) / 2);
    const bool high = ((index - RedirectionBaseRegister) & 1) != 0;
    const std::uint64_t entry = m_entries[pin].value;
    return high ? static_cast<std::uint32_t>(entry >> 32) : static_cast<std::uint32_t>(entry);
}

void IoApic::writeRegister(std::uint8_t index, std::uint32_t value)
{
    if (index == IoApicIdRegister)
        return;
    if (!redirectionRegister(index))
        return;

    const std::uint8_t pin = static_cast<std::uint8_t>((index - RedirectionBaseRegister) / 2);
    const bool high = ((index - RedirectionBaseRegister) & 1) != 0;
    RedirectionEntry& entry = m_entries[pin];
    if (high)
        entry.value = (entry.value & 0xffffffffull) | (static_cast<std::uint64_t>(value) << 32);
    else
        entry.value = (entry.value & 0xffffffff00000000ull) | value;
    maybeDeliverLocked(pin);
}

void IoApic::setIrqLine(std::uint8_t irq, bool asserted)
{
    if (irq >= m_entries.size())
        return;

    std::lock_guard lock(m_mutex);
    RedirectionEntry& entry = m_entries[irq];
    const bool wasAsserted = entry.lineAsserted;
    entry.lineAsserted = asserted;

    if (asserted && !wasAsserted)
        maybeDeliverLocked(irq);
}

void IoApic::eoi(std::uint8_t vector)
{
    std::lock_guard lock(m_mutex);
    for (std::uint8_t irq = 0; irq < m_entries.size(); ++irq) {
        RedirectionEntry& entry = m_entries[irq];
        if ((entry.value & VectorMask) != vector)
            continue;
        if ((entry.value & TriggerModeLevel) == 0)
            continue;
        entry.value &= ~RemoteIrr;
        maybeDeliverLocked(irq);
    }
}

void IoApic::maybeDeliverLocked(std::uint8_t irq)
{
    if (irq >= m_entries.size())
        return;
    const RedirectionEntry& entry = m_entries[irq];
    if (!entry.lineAsserted)
        return;
    if ((entry.value & InterruptMasked) != 0)
        return;
    if ((entry.value & VectorMask) == 0)
        return;
    if ((entry.value & TriggerModeLevel) != 0 && (entry.value & RemoteIrr) != 0)
        return;

    deliver(irq);
}

void IoApic::deliver(std::uint8_t irq)
{
    if (!m_msi)
        return;

    RedirectionEntry& entry = m_entries[irq];
    if ((entry.value & TriggerModeLevel) != 0)
        entry.value |= RemoteIrr;

    const std::uint8_t destination = static_cast<std::uint8_t>(entry.value >> 56);
    std::uint64_t address = 0xfee00000ull | (static_cast<std::uint64_t>(destination) << 12);
    if ((entry.value & DestinationModeLogical) != 0)
        address |= 1ull << 2;

    std::uint32_t data = static_cast<std::uint32_t>(entry.value & VectorMask);
    data |= static_cast<std::uint32_t>(entry.value & DeliveryModeMask);
    if ((entry.value & TriggerModeLevel) != 0)
        data |= (1u << 14) | (1u << 15);

    m_msi->signalMsi(address, data);
}

} // namespace tinyvmm
