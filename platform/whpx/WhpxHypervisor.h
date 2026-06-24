#pragma once

#include "core/Hypervisor.h"

#include <memory>
#include <string_view>

namespace tinyvmm {

// Windows hardware-acceleration backend built on the Windows Hypervisor Platform
// (WHPX). Currently a scaffold: the create()/run() paths report that the backend
// is not yet implemented.
class WhpxHypervisor final : public Hypervisor {
public:
    [[nodiscard]] static std::unique_ptr<Hypervisor> create();

    [[nodiscard]] std::string_view name() const override { return "WHPX"; }
    void mapMemory(const MemoryRegion& region) override;
    [[nodiscard]] std::unique_ptr<Vcpu> createVcpu(IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config) override;
};

} // namespace tinyvmm
