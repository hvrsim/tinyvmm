#pragma once

#include <cstdint>

namespace tinyvmm {

// Interface implemented by devices that respond to guest memory-mapped I/O
// (e.g. PCI BARs). Offsets are relative to the region's base address.
class MmioDevice {
public:
    virtual ~MmioDevice() = default;

    [[nodiscard]] virtual std::uint64_t mmioRead(std::uint64_t offset, std::uint8_t size) = 0;
    virtual void mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) = 0;
};

} // namespace tinyvmm
