#include "core/PciConfigSpace.h"

#include <algorithm>
#include <stdexcept>

namespace tinyvmm {

namespace {

    constexpr std::uint16_t CommandIoSpace = 1u << 0;
    constexpr std::uint16_t CommandMemorySpace = 1u << 1;
    constexpr std::uint16_t CommandBusMaster = 1u << 2;
    constexpr std::uint16_t StatusCapabilitiesList = 1u << 4;

    constexpr std::uint8_t CapabilityIdMsix = 0x11;
    constexpr std::uint8_t MsixControlEnable = 0x80; // High byte of message control: bit 15.
    constexpr std::uint8_t MsixControlFunctionMask = 0x40; // High byte of message control: bit 14.

    [[nodiscard]] constexpr std::uint8_t alignCapabilityOffset(std::uint8_t offset)
    {
        return static_cast<std::uint8_t>((offset + 3u) & ~3u);
    }

    [[nodiscard]] constexpr bool isPowerOfTwo(std::uint64_t value)
    {
        return value != 0 && (value & (value - 1)) == 0;
    }

    void putLe16(std::array<std::uint8_t, PciConfigSpace::Size>& config, std::size_t offset, std::uint16_t value)
    {
        config[offset] = static_cast<std::uint8_t>(value);
        config[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    }

    std::uint16_t getLe16(const std::array<std::uint8_t, PciConfigSpace::Size>& config, std::size_t offset)
    {
        return static_cast<std::uint16_t>(config[offset])
            | (static_cast<std::uint16_t>(config[offset + 1]) << 8);
    }

} // namespace

PciConfigSpace::PciConfigSpace(std::uint16_t vendorId, std::uint16_t deviceId)
{
    putLe16(m_config, 0x00, vendorId);
    putLe16(m_config, 0x02, deviceId);
    m_config[0x0e] = 0x00; // Type 0 endpoint header.
}

void PciConfigSpace::setRevisionId(std::uint8_t revisionId)
{
    m_config[0x08] = revisionId;
}

void PciConfigSpace::setClass(std::uint8_t classCode, std::uint8_t subclass, std::uint8_t programmingInterface)
{
    m_config[0x09] = programmingInterface;
    m_config[0x0a] = subclass;
    m_config[0x0b] = classCode;
}

void PciConfigSpace::setSubsystem(std::uint16_t vendorId, std::uint16_t deviceId)
{
    putLe16(m_config, 0x2c, vendorId);
    putLe16(m_config, 0x2e, deviceId);
}

void PciConfigSpace::setInterruptPin(std::uint8_t interruptPin)
{
    m_config[0x3d] = interruptPin;
}

void PciConfigSpace::setBar(std::uint8_t index, PciBarType type, std::uint64_t size, MmioDevice& device,
    bool prefetchable, std::uint64_t base)
{
    if (index >= PciBarCount)
        throw std::out_of_range("PCI BAR index is out of range");
    if (type == PciBarType::Unused)
        throw std::invalid_argument("PCI BAR type must not be Unused");
    if (!isPowerOfTwo(size))
        throw std::invalid_argument("PCI BAR size must be a non-zero power of two");
    if (type == PciBarType::Memory64 && index + 1 >= PciBarCount)
        throw std::invalid_argument("64-bit PCI BAR must have a high dword slot");

    m_bars[index] = { type, prefetchable, base & ~(size - 1), size, &device };
    if (type == PciBarType::Memory64)
        m_bars[index + 1] = {};
}

std::uint8_t PciConfigSpace::addCapability(std::span<const std::uint8_t> capability)
{
    if (capability.size() < 2)
        throw std::invalid_argument("PCI capability must include id and next fields");
    if (m_nextCapabilityOffset + capability.size() > m_config.size())
        throw std::out_of_range("PCI capability list exceeds config space");

    const std::uint8_t offset = m_nextCapabilityOffset;
    std::copy(capability.begin(), capability.end(), m_config.begin() + offset);
    m_config[offset + 1] = 0;

    if (m_lastCapabilityOffset != 0)
        m_config[m_lastCapabilityOffset + 1] = offset;
    else
        m_config[CapabilityPointerOffset] = offset;

    m_lastCapabilityOffset = offset;
    m_nextCapabilityOffset = alignCapabilityOffset(static_cast<std::uint8_t>(offset + capability.size()));
    putLe16(m_config, StatusOffset, static_cast<std::uint16_t>(getLe16(m_config, StatusOffset) | StatusCapabilitiesList));
    return offset;
}

void PciConfigSpace::addMsixCapability(std::uint16_t tableSize, std::uint8_t bir, std::uint32_t tableOffset, std::uint32_t pbaOffset)
{
    if (tableSize == 0 || tableSize > 2048)
        throw std::invalid_argument("MSI-X table size must be 1..2048");
    if ((bir & ~0x7u) != 0)
        throw std::invalid_argument("MSI-X BIR must be a BAR index 0..7");
    if ((tableOffset & 0x7u) != 0 || (pbaOffset & 0x7u) != 0)
        throw std::invalid_argument("MSI-X table and PBA offsets must be 8-byte aligned");

    std::array<std::uint8_t, 12> capability {};
    capability[0] = CapabilityIdMsix;
    // Message control: Table Size encoded as N-1 in bits 0..10; Enable and
    // Function Mask (bits 15/14) start clear.
    const std::uint16_t messageControl = static_cast<std::uint16_t>(tableSize - 1);
    capability[2] = static_cast<std::uint8_t>(messageControl);
    capability[3] = static_cast<std::uint8_t>(messageControl >> 8);
    const std::uint32_t tableField = (tableOffset & ~0x7u) | (bir & 0x7u);
    const std::uint32_t pbaField = (pbaOffset & ~0x7u) | (bir & 0x7u);
    for (std::size_t i = 0; i < 4; ++i) {
        capability[4 + i] = static_cast<std::uint8_t>(tableField >> (8 * i));
        capability[8 + i] = static_cast<std::uint8_t>(pbaField >> (8 * i));
    }

    m_msixCapOffset = addCapability(capability);
}

std::uint32_t PciConfigSpace::read(std::uint16_t offset, std::uint8_t size) const
{
    std::uint32_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i)
        value |= static_cast<std::uint32_t>(byteAt(static_cast<std::uint16_t>(offset + i))) << (8 * i);
    return value;
}

void PciConfigSpace::write(std::uint16_t offset, std::uint8_t size, std::uint32_t value)
{
    if (size == 4 && isBarDword(offset)) {
        writeBarDword(static_cast<std::uint8_t>((offset - BarOffset) / 4), value);
        return;
    }

    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint16_t byteOffset = static_cast<std::uint16_t>(offset + i);
        const auto byte = static_cast<std::uint8_t>(value >> (8 * i));

        if (byteOffset == CommandOffset || byteOffset == CommandOffset + 1)
            writeCommandByte(byteOffset, byte);
        else if (byteOffset == 0x3c)
            m_config[byteOffset] = byte; // Interrupt line is guest-programmable.
        else if (m_msixCapOffset != 0 && byteOffset == m_msixCapOffset + 3) {
            // High byte of MSI-X message control: only Enable (bit 15) and
            // Function Mask (bit 14) are writable; the table-size bits are not.
            constexpr std::uint8_t writableBits = MsixControlEnable | MsixControlFunctionMask;
            m_config[byteOffset] = static_cast<std::uint8_t>((m_config[byteOffset] & ~writableBits) | (byte & writableBits));
        }
    }
}

PciBar PciConfigSpace::bar(std::uint8_t index) const
{
    if (index >= PciBarCount)
        return {};

    const BarState& state = m_bars[index];
    return {
        state.type,
        state.prefetchable,
        state.base,
        state.size,
        state.device,
    };
}

void PciConfigSpace::setBarBase(std::uint8_t index, std::uint64_t base)
{
    if (index >= PciBarCount)
        throw std::out_of_range("PCI BAR index is out of range");

    BarState& state = m_bars[index];
    if (state.type == PciBarType::Unused)
        return;

    state.base = base & ~(state.size - 1);
}

bool PciConfigSpace::ioSpaceEnabled() const
{
    return (getLe16(m_config, CommandOffset) & CommandIoSpace) != 0;
}

bool PciConfigSpace::memorySpaceEnabled() const
{
    return (getLe16(m_config, CommandOffset) & CommandMemorySpace) != 0;
}

bool PciConfigSpace::busMasterEnabled() const
{
    return (getLe16(m_config, CommandOffset) & CommandBusMaster) != 0;
}

bool PciConfigSpace::msixEnabled() const
{
    return m_msixCapOffset != 0 && (m_config[m_msixCapOffset + 3] & MsixControlEnable) != 0;
}

bool PciConfigSpace::msixFunctionMasked() const
{
    return m_msixCapOffset != 0 && (m_config[m_msixCapOffset + 3] & MsixControlFunctionMask) != 0;
}

void PciConfigSpace::writeCommandByte(std::uint16_t offset, std::uint8_t value)
{
    m_config[offset] = value;
}

bool PciConfigSpace::isBarDword(std::uint16_t offset) const
{
    return offset >= BarOffset && offset < BarOffset + PciBarCount * 4 && ((offset - BarOffset) % 4) == 0;
}

std::uint8_t PciConfigSpace::owningBarForDword(std::uint8_t dwordIndex) const
{
    if (dwordIndex >= PciBarCount)
        return InvalidBarIndex;
    if (m_bars[dwordIndex].type != PciBarType::Unused)
        return dwordIndex;
    if (dwordIndex > 0 && m_bars[dwordIndex - 1].type == PciBarType::Memory64)
        return static_cast<std::uint8_t>(dwordIndex - 1);
    return InvalidBarIndex;
}

bool PciConfigSpace::isHighDword(std::uint8_t dwordIndex) const
{
    return dwordIndex > 0 && m_bars[dwordIndex - 1].type == PciBarType::Memory64;
}

std::uint32_t PciConfigSpace::barDwordValue(std::uint8_t dwordIndex) const
{
    const std::uint8_t barIndex = owningBarForDword(dwordIndex);
    if (barIndex == InvalidBarIndex)
        return 0;

    const BarState& state = m_bars[barIndex];
    const bool highDword = isHighDword(dwordIndex);
    if (m_probeBarIndex == barIndex) {
        const std::uint64_t mask = ~(state.size - 1);
        if (highDword)
            return static_cast<std::uint32_t>(mask >> 32);
        if (state.type == PciBarType::Io)
            return static_cast<std::uint32_t>(mask & 0xfffffffcull) | 0x1u;

        std::uint32_t flags = state.type == PciBarType::Memory64 ? 0x4u : 0u;
        if (state.prefetchable)
            flags |= 0x8u;
        return static_cast<std::uint32_t>(mask & 0xfffffff0ull) | flags;
    }

    if (highDword)
        return static_cast<std::uint32_t>(state.base >> 32);
    if (state.type == PciBarType::Io)
        return static_cast<std::uint32_t>(state.base & 0xfffffffcull) | 0x1u;

    std::uint32_t flags = state.type == PciBarType::Memory64 ? 0x4u : 0u;
    if (state.prefetchable)
        flags |= 0x8u;
    return static_cast<std::uint32_t>(state.base & 0xfffffff0ull) | flags;
}

void PciConfigSpace::writeBarDword(std::uint8_t dwordIndex, std::uint32_t value)
{
    const std::uint8_t barIndex = owningBarForDword(dwordIndex);
    if (barIndex == InvalidBarIndex)
        return;

    BarState& state = m_bars[barIndex];
    if (value == 0xffffffffu) {
        m_probeBarIndex = barIndex;
        return;
    }

    if (m_probeBarIndex == barIndex)
        m_probeBarIndex = InvalidBarIndex;

    if (isHighDword(dwordIndex)) {
        state.base = (state.base & 0xffffffffull) | (static_cast<std::uint64_t>(value) << 32);
        state.base &= ~(state.size - 1);
        return;
    }

    if (state.type == PciBarType::Io)
        state.base = value & 0xfffffffcull;
    else if (state.type == PciBarType::Memory64)
        state.base = (state.base & 0xffffffff00000000ull) | (value & 0xfffffff0ull);
    else
        state.base = value & 0xfffffff0ull;

    state.base &= ~(state.size - 1);
}

std::uint8_t PciConfigSpace::byteAt(std::uint16_t offset) const
{
    if (offset >= m_config.size())
        return 0;

    if (offset >= BarOffset && offset < BarOffset + PciBarCount * 4) {
        const std::uint8_t dwordIndex = static_cast<std::uint8_t>((offset - BarOffset) / 4);
        const std::uint8_t byteIndex = static_cast<std::uint8_t>((offset - BarOffset) % 4);
        return static_cast<std::uint8_t>(barDwordValue(dwordIndex) >> (8 * byteIndex));
    }

    return m_config[offset];
}

} // namespace tinyvmm
