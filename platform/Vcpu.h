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

} // namespace tinyvmm
