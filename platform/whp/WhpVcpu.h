#pragma once

#include "platform/Vcpu.h"

#include <atomic>
#include <cstdint>
#include <exception>
#include <memory>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// WinHvPlatform.h and WinHvEmulation.h depend on <windows.h> and on each other's
// declaration order, so they must not be alphabetically reordered by the include
// sorter.
// clang-format off
#include <WinHvPlatform.h>
#include <WinHvEmulation.h>
// clang-format on

namespace tinyvmm {

class GuestIoDispatcher;
class WhpHypervisor;

// A WHPX-backed virtual CPU. run() executes the guest with
// WHvRunVirtualProcessor and forwards trapped port I/O and MMIO through the
// Windows instruction emulator into the GuestIoDispatcher.
class WhpVcpu final : public Vcpu {
public:
    [[nodiscard]] static std::unique_ptr<Vcpu> create(
        std::uint32_t id, WHV_PARTITION_HANDLE partition, GuestIoDispatcher& io,
        const VcpuConfig& config, WhpHypervisor& hypervisor);
    ~WhpVcpu() override;

    WhpVcpu(const WhpVcpu&) = delete;
    WhpVcpu& operator=(const WhpVcpu&) = delete;

    void run() override;
    void requestStop() override;

private:
    WhpVcpu(std::uint32_t id, WHV_PARTITION_HANDLE partition, GuestIoDispatcher& io, WhpHypervisor& hypervisor);

    static void check(HRESULT result, const char* what);
    static HRESULT CALLBACK emulatorIoPortCallback(VOID* context, WHV_EMULATOR_IO_ACCESS_INFO* access);
    static HRESULT CALLBACK emulatorMemoryCallback(VOID* context, WHV_EMULATOR_MEMORY_ACCESS_INFO* access);
    static HRESULT CALLBACK emulatorGetRegistersCallback(VOID* context, const WHV_REGISTER_NAME* names, UINT32 count, WHV_REGISTER_VALUE* values);
    static HRESULT CALLBACK emulatorSetRegistersCallback(VOID* context, const WHV_REGISTER_NAME* names, UINT32 count, const WHV_REGISTER_VALUE* values);
    static HRESULT CALLBACK emulatorTranslateGvaPageCallback(VOID* context, WHV_GUEST_VIRTUAL_ADDRESS gva, WHV_TRANSLATE_GVA_FLAGS flags, WHV_TRANSLATE_GVA_RESULT_CODE* result, WHV_GUEST_PHYSICAL_ADDRESS* gpa);

    void createEmulator();
    void setupInitialState(const VcpuConfig& config);
    void setupFlatRealMode();
    void setupPvh(std::uint64_t entryPoint, std::uint64_t bootInfoAddress);
    void suspendUntilStartupIpi();
    void setRegisters(const WHV_REGISTER_NAME* names, UINT32 count, const WHV_REGISTER_VALUE* values);
    void getRegisters(const WHV_REGISTER_NAME* names, UINT32 count, WHV_REGISTER_VALUE* values);
    [[nodiscard]] std::uint64_t instructionPointer() const;
    [[nodiscard]] bool interruptsEnabled(const WHV_VP_EXIT_CONTEXT& context) const;

    void handleCpuid(const WHV_X64_CPUID_ACCESS_CONTEXT& cpuid, const WHV_VP_EXIT_CONTEXT& context);
    [[nodiscard]] HRESULT emulateIo(WHV_EMULATOR_IO_ACCESS_INFO& access);
    [[nodiscard]] HRESULT emulateMemory(WHV_EMULATOR_MEMORY_ACCESS_INFO& access);
    void rethrowCallbackException();

    std::uint32_t m_id { 0 };
    WHV_PARTITION_HANDLE m_partition { nullptr };
    WHV_EMULATOR_HANDLE m_emulator { nullptr };
    GuestIoDispatcher& m_io;
    WhpHypervisor& m_hypervisor;
    std::atomic_bool m_stopRequested { false };
    std::exception_ptr m_callbackException;
};

} // namespace tinyvmm
