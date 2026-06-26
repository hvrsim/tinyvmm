#pragma once

#include "core/Vcpu.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhvemulation.h>
#include <winhvplatform.h>

#include <cstdint>
#include <exception>
#include <memory>

namespace tinyvmm {

class IoBus;
class MmioBus;
class WhpxHypervisor;

// A WHPX-backed virtual CPU. run() executes the guest with WHvRunVirtualProcessor
// and uses the WinHvEmulation instruction emulator to forward trapped port I/O to
// the IoBus and MMIO to the MmioBus, until the guest halts with interrupts masked.
class WhpxVcpu final : public Vcpu {
public:
    [[nodiscard]] static std::unique_ptr<Vcpu> create(WhpxHypervisor& hypervisor, std::uint32_t vpIndex, IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config);
    ~WhpxVcpu() override;

    WhpxVcpu(const WhpxVcpu&) = delete;
    WhpxVcpu& operator=(const WhpxVcpu&) = delete;

    void run() override;

private:
    WhpxVcpu(WhpxHypervisor& hypervisor, std::uint32_t vpIndex, WHV_PARTITION_HANDLE partition, WHV_EMULATOR_HANDLE emulator, IoBus& ioBus, MmioBus& mmioBus);

    void resetToRealMode();
    void setupPvh(std::uint64_t entryPoint, std::uint64_t bootInfoAddress);
    void kickOutOfHalt();
    [[nodiscard]] bool consumeCallbackOutcome();

    // Fast-path port I/O completion: write a read result into RAX with the
    // instruction's width and advance RIP past the I/O instruction. Mirrors
    // QEMU's whpx_handle_portio / whpx_bump_rip.
    void completeIoRead(const WHV_VP_EXIT_CONTEXT& vp, std::uint64_t rax, std::uint8_t size, std::uint32_t value);
    void completeMsrRead(const WHV_VP_EXIT_CONTEXT& vp, std::uint64_t value);
    void advanceInstruction(const WHV_VP_EXIT_CONTEXT& vp);
    void handleMsrAccess(const WHV_RUN_VP_EXIT_CONTEXT& exit);

    // WinHvEmulation callbacks (C boundary): dispatch to the buses / registers.
    static HRESULT CALLBACK onIoPortAccess(VOID* context, WHV_EMULATOR_IO_ACCESS_INFO* access);
    static HRESULT CALLBACK onMemoryAccess(VOID* context, WHV_EMULATOR_MEMORY_ACCESS_INFO* access);
    static HRESULT CALLBACK onGetRegisters(VOID* context, const WHV_REGISTER_NAME* names, UINT32 count, WHV_REGISTER_VALUE* values);
    static HRESULT CALLBACK onSetRegisters(VOID* context, const WHV_REGISTER_NAME* names, UINT32 count, const WHV_REGISTER_VALUE* values);
    static HRESULT CALLBACK onTranslateGva(VOID* context, WHV_GUEST_VIRTUAL_ADDRESS gva, WHV_TRANSLATE_GVA_FLAGS flags, WHV_TRANSLATE_GVA_RESULT_CODE* result, WHV_GUEST_PHYSICAL_ADDRESS* gpa);

    WhpxHypervisor& m_hypervisor;
    std::uint32_t m_vpIndex { 0 };
    WHV_PARTITION_HANDLE m_partition { nullptr };
    WHV_EMULATOR_HANDLE m_emulator { nullptr };
    IoBus& m_ioBus;
    MmioBus& m_mmioBus;
    std::uint64_t m_miscFeaturesEnables { 0 };

    // Set by the emulation callbacks (which must not throw across the C boundary)
    // and consumed after each emulation step.
    bool m_guestExitRequested { false };
    std::exception_ptr m_callbackException;
};

} // namespace tinyvmm
