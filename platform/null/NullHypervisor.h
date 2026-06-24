#pragma once

#include "core/Hypervisor.h"

#include <memory>
#include <string_view>

namespace tinyvmm {

// Fallback backend for platforms without a hardware-acceleration implementation.
// It allows tinyvmm to build everywhere; attempting to run a guest reports that
// no accelerator is available.
class NullHypervisor final : public Hypervisor {
public:
    [[nodiscard]] static std::unique_ptr<Hypervisor> create();

    [[nodiscard]] std::string_view name() const override { return "null"; }
    void mapMemory(const MemoryRegion& region) override;
    [[nodiscard]] std::unique_ptr<Vcpu> createVcpu(IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config) override;
};

} // namespace tinyvmm
