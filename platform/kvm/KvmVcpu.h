#pragma once

#include "core/Vcpu.h"

#include <cstddef>
#include <memory>

struct kvm_run;

namespace tinyvmm {

class IoBus;

// A KVM-backed virtual CPU. run() executes the guest with KVM_RUN and forwards
// trapped port I/O to the IoBus until the guest issues a HLT.
class KvmVcpu final : public Vcpu {
public:
    static std::unique_ptr<Vcpu> create(int vcpuFd, std::size_t mmapSize, IoBus& ioBus, const VcpuConfig& config);
    ~KvmVcpu() override;

    KvmVcpu(const KvmVcpu&) = delete;
    KvmVcpu& operator=(const KvmVcpu&) = delete;

    void run() override;

private:
    KvmVcpu(int vcpuFd, std::size_t mmapSize, ::kvm_run* run, IoBus& ioBus);

    void resetToRealMode();
    void setupPvh(std::uint64_t entryPoint, std::uint64_t bootInfoAddress);
    [[nodiscard]] std::uint64_t instructionPointer() const;

    int m_vcpuFd { -1 };
    std::size_t m_mmapSize { 0 };
    ::kvm_run* m_run { nullptr };
    IoBus& m_ioBus;
};

} // namespace tinyvmm
