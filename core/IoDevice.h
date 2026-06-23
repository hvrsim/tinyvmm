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

} // namespace tinyvmm
