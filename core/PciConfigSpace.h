#pragma once

#include "core/PciDevice.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace tinyvmm {

class PciConfigSpace {
public:
    static constexpr std::size_t Size = 256;

    PciConfigSpace(std::uint16_t vendorId, std::uint16_t deviceId);

    void setRevisionId(std::uint8_t revisionId);
    void setClass(std::uint8_t classCode, std::uint8_t subclass, std::uint8_t programmingInterface);
    void setSubsystem(std::uint16_t vendorId, std::uint16_t deviceId);
    void setInterruptPin(std::uint8_t interruptPin);
    void setBar(std::uint8_t index, PciBarType type, std::uint64_t size, MmioDevice& device,
        bool prefetchable = false, std::uint64_t base = 0);
    std::uint8_t addCapability(std::span<const std::uint8_t> capability);

    // Adds an MSI-X capability describing a table of tableSize vectors and its
    // pending-bit array, both living in BAR `bir` at the given byte offsets.
    void addMsixCapability(std::uint16_t tableSize, std::uint8_t bir, std::uint32_t tableOffset, std::uint32_t pbaOffset);

    [[nodiscard]] std::uint32_t read(std::uint16_t offset, std::uint8_t size) const;
    void write(std::uint16_t offset, std::uint8_t size, std::uint32_t value);

    [[nodiscard]] std::uint8_t barCount() const { return PciBarCount; }
    [[nodiscard]] PciBar bar(std::uint8_t index) const;
    void setBarBase(std::uint8_t index, std::uint64_t base);

    [[nodiscard]] bool ioSpaceEnabled() const;
    [[nodiscard]] bool memorySpaceEnabled() const;
    [[nodiscard]] bool busMasterEnabled() const;

    [[nodiscard]] bool msixEnabled() const;
    [[nodiscard]] bool msixFunctionMasked() const;

private:
    static constexpr std::uint16_t CommandOffset = 0x04;
    static constexpr std::uint16_t StatusOffset = 0x06;
    static constexpr std::uint16_t BarOffset = 0x10;
    static constexpr std::uint16_t CapabilityPointerOffset = 0x34;
    static constexpr std::uint8_t InvalidBarIndex = 0xff;

    struct BarState {
        PciBarType type { PciBarType::Unused };
        bool prefetchable { false };
        std::uint64_t base { 0 };
        std::uint64_t size { 0 };
        MmioDevice* device { nullptr };
    };

    void writeCommandByte(std::uint16_t offset, std::uint8_t value);
    [[nodiscard]] bool isBarDword(std::uint16_t offset) const;
    [[nodiscard]] std::uint8_t owningBarForDword(std::uint8_t dwordIndex) const;
    [[nodiscard]] bool isHighDword(std::uint8_t dwordIndex) const;
    [[nodiscard]] std::uint32_t barDwordValue(std::uint8_t dwordIndex) const;
    void writeBarDword(std::uint8_t dwordIndex, std::uint32_t value);
    [[nodiscard]] std::uint8_t byteAt(std::uint16_t offset) const;

    std::array<std::uint8_t, Size> m_config {};
    std::array<BarState, PciBarCount> m_bars {};
    std::uint8_t m_nextCapabilityOffset { 0x40 };
    std::uint8_t m_lastCapabilityOffset { 0 };
    std::uint8_t m_msixCapOffset { 0 };
    std::uint8_t m_probeBarIndex { InvalidBarIndex };
};

} // namespace tinyvmm
