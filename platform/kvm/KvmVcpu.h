#pragma once

#include "core/Vcpu.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <mutex>

#include <pthread.h>

struct kvm_run;

namespace tinyvmm {

class IoBus;
class KvmHypervisor;
class MmioBus;

// A KVM-backed virtual CPU. run() executes the guest with KVM_RUN and forwards
// trapped port I/O to the IoBus until the guest issues a HLT.
class KvmVcpu final : public Vcpu {
public:
    [[nodiscard]] static std::unique_ptr<Vcpu> create(std::uint32_t id, int vcpuFd, std::size_t mmapSize, IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config, KvmHypervisor* hypervisor = nullptr);
    ~KvmVcpu() override;

    KvmVcpu(const KvmVcpu&) = delete;
    KvmVcpu& operator=(const KvmVcpu&) = delete;

    void run() override;
    void requestStop() override;

private:
    KvmVcpu(std::uint32_t id, int vcpuFd, std::size_t mmapSize, ::kvm_run* run, IoBus& ioBus, MmioBus& mmioBus, KvmHypervisor* hypervisor);

    void resetToRealMode();
    void setupPvh(std::uint64_t entryPoint, std::uint64_t bootInfoAddress);
    void setMultiprocessorState(std::uint32_t state);
    [[nodiscard]] std::uint64_t instructionPointer() const;
    [[nodiscard]] bool interruptsEnabled() const;
    void markRunThread();
    void clearRunThread();

    int m_vcpuFd { -1 };
    std::uint32_t m_id { 0 };
    std::size_t m_mmapSize { 0 };
    ::kvm_run* m_run { nullptr };
    IoBus& m_ioBus;
    MmioBus& m_mmioBus;
    KvmHypervisor* m_hypervisor { nullptr };
    std::atomic_bool m_stopRequested { false };
    std::mutex m_runThreadMutex;
    pthread_t m_runThread {};
    bool m_runThreadValid { false };
};

} // namespace tinyvmm
