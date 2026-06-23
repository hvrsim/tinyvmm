#pragma once

#include <cstdint>

namespace tinyvmm {

// Interface implemented by emulated PCI functions. Offsets are byte offsets into
// the 256-byte PCI configuration space; size is 1, 2, or 4 bytes.
class PciDevice {
public:
    virtual ~PciDevice() = default;

    [[nodiscard]] virtual std::uint32_t configRead(std::uint16_t offset, std::uint8_t size) = 0;
    virtual void configWrite(std::uint16_t offset, std::uint8_t size, std::uint32_t value) = 0;
};

} // namespace tinyvmm
