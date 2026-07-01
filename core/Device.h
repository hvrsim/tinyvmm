#pragma once

#include <cstdint>

namespace tinyvmm {

// Interface implemented by emulated devices that respond to guest port I/O.
// Concrete implementations live under the devices/ tree.
class IoDevice {
public:
    virtual ~IoDevice() = default;

    [[nodiscard]] virtual std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) = 0;
    virtual void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) = 0;
};

// Interface implemented by devices that respond to guest memory-mapped I/O
// (e.g. PCI BARs). Offsets are relative to the region's base address.
class MmioDevice {
public:
    virtual ~MmioDevice() = default;

    [[nodiscard]] virtual std::uint64_t mmioRead(std::uint64_t offset, std::uint8_t size) = 0;
    virtual void mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) = 0;
};

// Thrown by a device to request that the guest stop running and the VM shut down
// cleanly (e.g. a test payload signalling completion via the debug-exit port).
struct GuestExitRequested {
    std::uint32_t code { 0 };
};

} // namespace tinyvmm
