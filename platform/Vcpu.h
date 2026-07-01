#pragma once

#include <cstdint>

namespace tinyvmm {

inline constexpr std::uint32_t MaxVcpuCount = 255;

// Selects the initial architectural state a vCPU starts in.
enum class CpuBootMode {
    FlatRealMode, // Real mode starting at guest physical address 0.
    ResetVector, // Architectural reset state starting at 0xFFFFFFF0 (firmware).
    Pvh32, // 32-bit protected mode at a PVH entry point (direct kernel/firmware boot).
};

// Initial configuration for a vCPU. entryPoint and bootInfoAddress are only used
// by CpuBootMode::Pvh32, where the CPU starts at entryPoint with %ebx pointing at
// the hvm_start_info structure at bootInfoAddress.
struct VcpuConfig {
    CpuBootMode bootMode { CpuBootMode::FlatRealMode };
    std::uint64_t entryPoint { 0 };
    std::uint64_t bootInfoAddress { 0 };
    std::uint32_t cpuCount { 1 };
};

// Abstract virtual CPU. A backend-specific implementation drives the guest with
// run(), dispatching trapped I/O through a GuestIoDispatcher until the guest halts.
class Vcpu {
public:
    virtual ~Vcpu() = default;

    virtual void run() = 0;
    virtual void requestStop() { }
};

// The seam between a platform vCPU and the core device model. A backend calls
// these when a vCPU traps on a guest port-I/O or memory-mapped-I/O access; the
// core engine implements the interface (see core/DeviceBus.h) and routes the
// access to the registered device. Keeping the contract here lets platform stay
// independent of core: the backend depends only on this interface, never on the
// concrete device bus.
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
