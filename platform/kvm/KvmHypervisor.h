#pragma once

#include "core/Hypervisor.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>

namespace tinyvmm {

// Linux hardware-acceleration backend built on the KVM API (/dev/kvm).
class KvmHypervisor final : public Hypervisor {
public:
    [[nodiscard]] static std::unique_ptr<Hypervisor> create();
    ~KvmHypervisor() override;

    KvmHypervisor(const KvmHypervisor&) = delete;
    KvmHypervisor& operator=(const KvmHypervisor&) = delete;

    [[nodiscard]] std::string_view name() const override { return "KVM"; }
    void createInterruptController() override;
    void mapMemory(const MemoryRegion& region) override;
    [[nodiscard]] std::unique_ptr<Vcpu> createVcpu(IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config) override;

private:
    KvmHypervisor(int kvmFd, int vmFd, std::size_t vcpuMmapSize);

    void configureCpuid(int vcpuFd);

    int m_kvmFd { -1 };
    int m_vmFd { -1 };
    std::size_t m_vcpuMmapSize { 0 };
    std::uint32_t m_nextSlot { 0 };
};

} // namespace tinyvmm
