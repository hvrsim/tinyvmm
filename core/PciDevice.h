#pragma once

#include <cstdint>

namespace tinyvmm {

class MmioDevice;

inline constexpr std::uint8_t PciBarCount = 6;
inline constexpr std::uint64_t PciMmioWindowBase = 0xc0000000ull;
inline constexpr std::uint64_t PciMmioWindowSize = 0x10000000ull;
inline constexpr std::uint64_t PciEcamBase = 0xe0000000ull;
inline constexpr std::uint64_t PciEcamWindowSize = 0x10000000ull;

enum class PciBarType {
    Unused,
    Io,
    Memory32,
    Memory64,
};

struct PciBar {
    PciBarType type { PciBarType::Unused };
    bool prefetchable { false };
    std::uint64_t base { 0 };
    std::uint64_t size { 0 };
    MmioDevice* device { nullptr };
};

// Interface implemented by emulated PCI functions. Offsets are byte offsets into
// the 256-byte PCI configuration space; size is 1, 2, or 4 bytes.
class PciDevice {
public:
    virtual ~PciDevice() = default;

    [[nodiscard]] virtual std::uint32_t configRead(std::uint16_t offset, std::uint8_t size) = 0;
    virtual void configWrite(std::uint16_t offset, std::uint8_t size, std::uint32_t value) = 0;

    [[nodiscard]] virtual std::uint8_t barCount() const { return 0; }
    [[nodiscard]] virtual PciBar bar(std::uint8_t) const { return {}; }
    virtual void setBarBase(std::uint8_t, std::uint64_t) { }

    [[nodiscard]] virtual bool ioSpaceEnabled() const { return true; }
    [[nodiscard]] virtual bool memorySpaceEnabled() const { return true; }
    [[nodiscard]] virtual bool busMasterEnabled() const { return true; }
};

} // namespace tinyvmm
