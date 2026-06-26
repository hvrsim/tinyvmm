#pragma once

#include "core/Hypervisor.h"
#include "core/LegacyInterruptController.h"
#include "core/MsiController.h"
#include "platform/whpx/WhpxIoApic.h"
#include "platform/whpx/WhpxPit.h"

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>

namespace tinyvmm {

// Linux hardware-acceleration backend built on the KVM API (/dev/kvm).
class KvmHypervisor final : public Hypervisor, public MsiController, public LegacyInterruptController {
public:
    [[nodiscard]] static std::unique_ptr<Hypervisor> create();
    ~KvmHypervisor() override;

    KvmHypervisor(const KvmHypervisor&) = delete;
    KvmHypervisor& operator=(const KvmHypervisor&) = delete;

    [[nodiscard]] std::string_view name() const override { return "KVM"; }
    [[nodiscard]] MsiController* msiController() override { return this; }
    [[nodiscard]] LegacyInterruptController* legacyInterruptController() override { return this; }
    void createInterruptController() override;
    void mapMemory(const MemoryRegion& region) override;
    [[nodiscard]] std::unique_ptr<Vcpu> createVcpu(IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config) override;

    void signalMsi(std::uint64_t address, std::uint32_t data) override;
    void setIrqLine(std::uint8_t irq, bool asserted) override;
    void endOfInterrupt(std::uint8_t vector) { m_ioApic.endOfInterrupt(vector); }
    void waitForInterrupt();

private:
    KvmHypervisor(int kvmFd, int vmFd, std::size_t vcpuMmapSize);

    void configureCpuid(int vcpuFd);

    int m_kvmFd { -1 };
    int m_vmFd { -1 };
    std::size_t m_vcpuMmapSize { 0 };
    std::uint32_t m_nextSlot { 0 };
    bool m_interruptControllerEnabled { false };
    bool m_devicesRegistered { false };
    WhpxIoApic m_ioApic;
    WhpxPit m_pit;

    std::mutex m_interruptMutex;
    std::condition_variable m_interruptCondition;
    bool m_interruptPending { false };
};

} // namespace tinyvmm
