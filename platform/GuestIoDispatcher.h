#pragma once

#include <cstdint>

namespace tinyvmm {

// The seam between a platform vCPU and the core device model. A backend calls
// these when a vCPU traps on a guest port-I/O or memory-mapped-I/O access; the
// core engine implements the interface (see core/GuestIoRouter.h) and routes the
// access to the registered device. Keeping the contract here lets platform stay
// independent of core: the backend depends only on this interface, never on the
// concrete IoBus / MmioBus.
class GuestIoDispatcher {
public:
    virtual ~GuestIoDispatcher() = default;

    // Port I/O (x86 IN/OUT). size is 1, 2 or 4 bytes.
    [[nodiscard]] virtual std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) = 0;
    virtual void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) = 0;

    // Memory-mapped I/O. Both return false when no device claims the address, so
    // the backend can apply its default policy (absent reads as all-ones, writes
    // dropped).
    [[nodiscard]] virtual bool mmioRead(std::uint64_t address, std::uint8_t size, std::uint64_t& value) = 0;
    [[nodiscard]] virtual bool mmioWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value) = 0;
};

} // namespace tinyvmm
