#pragma once

#include "platform/EventNotifier.h"
#include "platform/Hypervisor.h"
#include "platform/InterruptController.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include <linux/kvm.h>

namespace tinyvmm {

// Linux hardware-acceleration backend built on the KVM API (/dev/kvm).
class KvmHypervisor final : public Hypervisor, public MsiController, public LegacyInterruptController, public EventController {
public:
    [[nodiscard]] static std::unique_ptr<Hypervisor> create();
    ~KvmHypervisor() override;

    KvmHypervisor(const KvmHypervisor&) = delete;
    KvmHypervisor& operator=(const KvmHypervisor&) = delete;

    [[nodiscard]] std::string_view name() const override { return "KVM"; }
    [[nodiscard]] MsiController* msiController() override { return this; }
    [[nodiscard]] LegacyInterruptController* legacyInterruptController() override { return this; }
    [[nodiscard]] EventController* eventController() override { return this; }
    void createInterruptController() override;
    void mapMemory(const MemoryRegion& region) override;
    [[nodiscard]] std::unique_ptr<Vcpu> createVcpu(std::uint32_t id, GuestIoDispatcher& io, const VcpuConfig& config) override;

    void signalMsi(std::uint64_t address, std::uint32_t data) override;
    void setIrqLine(std::uint8_t irq, bool asserted) override;
    void waitForInterrupt();

    [[nodiscard]] std::unique_ptr<EventNotifier> createEventNotifier() override;
    [[nodiscard]] std::unique_ptr<EventRegistration> registerMmioEvent(
        std::uint64_t address, std::uint32_t length, EventNotifier& notifier) override;
    [[nodiscard]] std::unique_ptr<EventRegistration> registerMsiEvent(
        EventNotifier& notifier, std::uint64_t address, std::uint32_t data) override;

private:
    KvmHypervisor(int kvmFd, int vmFd, std::size_t vcpuMmapSize);

    void configureCpuid(int vcpuFd, std::uint32_t vcpuId, std::uint32_t vcpuCount);
    void notifyInterrupt();
    void unregisterMmioEvent(std::uint64_t address, std::uint32_t length, int fd);
    void unregisterMsiEvent(std::uint32_t gsi, int fd);
    [[nodiscard]] std::uint32_t addMsiRoute(std::uint64_t address, std::uint32_t data);
    void removeMsiRoute(std::uint32_t gsi);
    [[nodiscard]] bool applyIrqRoutesLocked();

    int m_kvmFd { -1 };
    int m_vmFd { -1 };
    std::size_t m_vcpuMmapSize { 0 };
    std::uint32_t m_nextSlot { 0 };
    bool m_interruptControllerEnabled { false };

    std::mutex m_vmIoctlMutex;
    std::mutex m_irqRouteMutex;
    std::mutex m_interruptMutex;
    std::condition_variable m_interruptCondition;
    std::atomic<int> m_interruptWaiters { 0 };
    std::vector<kvm_irq_routing_entry> m_msiRoutes;
    std::uint32_t m_nextMsiGsi { 32 };
    bool m_irqfdSupported { false };
    bool m_ioeventfdSupported { false };
    bool m_ioeventfdAnyLength { false };
};

} // namespace tinyvmm
