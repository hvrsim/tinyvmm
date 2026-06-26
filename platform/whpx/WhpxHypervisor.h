#pragma once

#include "core/Hypervisor.h"
#include "core/LegacyInterruptController.h"
#include "core/MsiController.h"
#include "platform/whpx/WhpxIoApic.h"
#include "platform/whpx/WhpxPit.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhvplatform.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
namespace tinyvmm {

// Windows hardware-acceleration backend built on the Windows Hypervisor Platform
// (WHPX). It mirrors the KVM backend: WHPX emulates the local APIC in-hypervisor,
// while this class emulates the I/O APIC and translates MSI / legacy IRQ requests
// into WHvRequestInterrupt calls.
class WhpxHypervisor final : public Hypervisor, public MsiController, public LegacyInterruptController {
public:
    [[nodiscard]] static std::unique_ptr<Hypervisor> create();
    ~WhpxHypervisor() override;

    WhpxHypervisor(const WhpxHypervisor&) = delete;
    WhpxHypervisor& operator=(const WhpxHypervisor&) = delete;

    [[nodiscard]] std::string_view name() const override { return "WHPX"; }
    [[nodiscard]] MsiController* msiController() override { return this; }
    [[nodiscard]] LegacyInterruptController* legacyInterruptController() override { return this; }
    void createInterruptController() override;
    void mapMemory(const MemoryRegion& region) override;
    [[nodiscard]] std::unique_ptr<Vcpu> createVcpu(IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config) override;

    void signalMsi(std::uint64_t address, std::uint32_t data) override;
    void setIrqLine(std::uint8_t irq, bool asserted) override;

    // Used by WhpxVcpu.
    [[nodiscard]] WHV_PARTITION_HANDLE partition() const { return m_partition; }
    void waitForInterrupt();
    void endOfInterrupt(std::uint8_t vector) { m_ioApic.endOfInterrupt(vector); }

private:
    explicit WhpxHypervisor(WHV_PARTITION_HANDLE partition);

    void notifyInterrupt();

    WHV_PARTITION_HANDLE m_partition { nullptr };
    bool m_interruptControllerEnabled { false };
    bool m_devicesRegistered { false };
    WhpxIoApic m_ioApic;
    WhpxPit m_pit;

    std::mutex m_interruptMutex;
    std::condition_variable m_interruptCondition;
    bool m_interruptPending { false };
};

} // namespace tinyvmm
