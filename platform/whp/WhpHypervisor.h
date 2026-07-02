#pragma once

#include "platform/Hypervisor.h"
#include "platform/InterruptController.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <WinHvPlatform.h>

namespace tinyvmm {

// Windows hardware-acceleration backend built on Windows Hypervisor Platform.
class WhpHypervisor final : public Hypervisor, public MsiController {
public:
    [[nodiscard]] static std::unique_ptr<Hypervisor> create(std::uint32_t cpuCount);
    ~WhpHypervisor() override;

    WhpHypervisor(const WhpHypervisor&) = delete;
    WhpHypervisor& operator=(const WhpHypervisor&) = delete;

    [[nodiscard]] std::string_view name() const override { return "WHPX"; }
    [[nodiscard]] MsiController* msiController() override { return this; }
    void createInterruptController() override;
    void mapMemory(const MemoryRegion& region) override;
    [[nodiscard]] std::unique_ptr<Vcpu> createVcpu(std::uint32_t id, GuestIoDispatcher& io, const VcpuConfig& config) override;

    void signalMsi(std::uint64_t address, std::uint32_t data) override;
    void waitForInterrupt();
    [[nodiscard]] WHV_PARTITION_HANDLE partition() const { return m_partition; }
    [[nodiscard]] std::uint32_t cpuCount() const { return m_cpuCount; }
    static void check(HRESULT result, const char* what);

private:
    WhpHypervisor(WHV_PARTITION_HANDLE partition, std::uint32_t cpuCount);

    static void configureSyntheticProcessorFeatures(WHV_PARTITION_HANDLE partition);

    void notifyInterrupt();

    WHV_PARTITION_HANDLE m_partition { nullptr };
    std::uint32_t m_cpuCount { 1 };
    std::mutex m_partitionMutex;
    std::mutex m_interruptMutex;
    std::condition_variable m_interruptCondition;
    std::atomic<int> m_interruptWaiters { 0 };
};

} // namespace tinyvmm
