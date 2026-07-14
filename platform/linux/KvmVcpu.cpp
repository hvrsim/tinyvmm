#include "platform/linux/KvmVcpu.h"

#include "platform/linux/KvmHypervisor.h"

#include <linux/kvm.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <format>
#include <iostream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

// The KVM guest bring-up below is x86-64 specific (real-mode/PVH entry state,
// GDT/IDT layout, segment registers, CPUID). An AArch64 KVM vCPU is a separate
// backend (KVM_ARM_VCPU_INIT, GICv3, virtio-mmio, FDT boot) — see AGENTS.md.
#if !defined(__x86_64__)
#error "platform/linux/KvmVcpu.cpp implements the x86-64 vCPU; no AArch64 backend yet"
#endif

namespace tinyvmm {

namespace {

    [[noreturn]] void throwErrno(const char* what)
    {
        throw std::system_error(errno, std::generic_category(), what);
    }

    // Lightweight execution tracing, enabled by setting TINYVMM_TRACE in the
    // environment. Prints each KVM exit to stderr to aid bring-up of new guests.
    bool traceEnabled()
    {
        static const bool enabled = std::getenv("TINYVMM_TRACE") != nullptr;
        return enabled;
    }

    template <typename... Args>
    void trace(std::format_string<Args...> format, Args&&... args)
    {
        std::cerr << std::format(format, std::forward<Args>(args)...);
    }

    constexpr std::uint64_t BootGdtStart = 0x500;
    constexpr std::uint64_t BootIdtStart = 0x520;
    constexpr std::size_t BootGdtBytes = 4 * sizeof(std::uint64_t);
    constexpr std::uint64_t RflagsInterruptEnable = 1ull << 9;
    constexpr int KvmKickSignal = SIGUSR1;

    extern "C" void handleKvmKick(int)
    {
    }

    void installKvmKickHandler()
    {
        static const bool installed = [] {
            struct sigaction action {};
            action.sa_handler = handleKvmKick;
            ::sigemptyset(&action.sa_mask);
            action.sa_flags = 0;
            ::sigaction(KvmKickSignal, &action, nullptr);
            return true;
        }();
        static_cast<void>(installed);
    }

} // namespace

std::unique_ptr<Vcpu> KvmVcpu::create(std::uint32_t id, int vcpuFd, std::size_t mmapSize, GuestIoDispatcher& io, const VcpuConfig& config, KvmHypervisor* hypervisor)
{
    void* mapping = ::mmap(nullptr, mmapSize, PROT_READ | PROT_WRITE, MAP_SHARED, vcpuFd, 0);
    if (mapping == MAP_FAILED) {
        ::close(vcpuFd);
        throwErrno("mmap(kvm_run)");
    }

    std::unique_ptr<KvmVcpu> vcpu(new KvmVcpu(id, vcpuFd, mmapSize, static_cast<::kvm_run*>(mapping), io, hypervisor));

    if (id == 0) {
        switch (config.bootMode) {
        case CpuBootMode::FlatRealMode:
            vcpu->resetToRealMode();
            break;
        case CpuBootMode::ResetVector:
            // Keep KVM's architectural reset state (CS:IP = 0xF000:0xFFF0, i.e.
            // linear 0xFFFFFFF0), which is where firmware expects to start.
            break;
        case CpuBootMode::Pvh32:
            vcpu->setupPvh(config.entryPoint, config.bootInfoAddress);
            break;
        }
        vcpu->setMultiprocessorState(KVM_MP_STATE_RUNNABLE);
    } else {
        vcpu->setMultiprocessorState(KVM_MP_STATE_UNINITIALIZED);
    }

    return vcpu;
}

KvmVcpu::KvmVcpu(std::uint32_t id, int vcpuFd, std::size_t mmapSize, ::kvm_run* run, GuestIoDispatcher& io, KvmHypervisor* hypervisor)
    : m_vcpuFd(vcpuFd)
    , m_id(id)
    , m_mmapSize(mmapSize)
    , m_run(run)
    , m_io(io)
    , m_hypervisor(hypervisor)
{
    installKvmKickHandler();
}

KvmVcpu::~KvmVcpu()
{
    if (m_run)
        ::munmap(m_run, m_mmapSize);
    if (m_vcpuFd >= 0)
        ::close(m_vcpuFd);
}

void KvmVcpu::resetToRealMode()
{
    kvm_sregs sregs {};
    if (::ioctl(m_vcpuFd, KVM_GET_SREGS, &sregs) < 0)
        throwErrno("KVM_GET_SREGS");

    // Flat real mode starting at guest physical address 0.
    sregs.cs.base = 0;
    sregs.cs.selector = 0;
    if (::ioctl(m_vcpuFd, KVM_SET_SREGS, &sregs) < 0)
        throwErrno("KVM_SET_SREGS");

    kvm_regs regs {};
    regs.rip = 0;
    regs.rflags = 0x2; // Bit 1 is reserved and must be set.
    if (::ioctl(m_vcpuFd, KVM_SET_REGS, &regs) < 0)
        throwErrno("KVM_SET_REGS");
}

// Configures flat 32-bit protected mode for a PVH entry point. The PVH boot
// protocol enters with paging disabled, flat 4GiB code/data segments, %ebx
// holding the physical address of the hvm_start_info structure, and %eip at the
// 32-bit entry point.
void KvmVcpu::setupPvh(std::uint64_t entryPoint, std::uint64_t bootInfoAddress)
{
    kvm_sregs sregs {};
    if (::ioctl(m_vcpuFd, KVM_GET_SREGS, &sregs) < 0)
        throwErrno("KVM_GET_SREGS");

    kvm_segment code {};
    code.base = 0;
    code.limit = 0xffffffff;
    code.selector = 0x08;
    code.type = 0xb; // Execute/read, accessed.
    code.present = 1;
    code.dpl = 0;
    code.db = 1; // 32-bit.
    code.s = 1; // Code/data (not a system segment).
    code.l = 0;
    code.g = 1; // 4KiB granularity.

    kvm_segment data = code;
    data.selector = 0x10;
    data.type = 0x3; // Read/write, accessed.

    kvm_segment task = data;
    task.selector = 0x18;
    task.type = 0xb; // 32-bit available TSS, accessed.
    task.s = 0;
    task.limit = 0x67;
    task.g = 0;

    sregs.cs = code;
    sregs.ds = data;
    sregs.es = data;
    sregs.fs = data;
    sregs.gs = data;
    sregs.ss = data;
    sregs.tr = task;
    sregs.gdt.base = BootGdtStart;
    sregs.gdt.limit = static_cast<std::uint16_t>(BootGdtBytes - 1);
    sregs.idt.base = BootIdtStart;
    sregs.idt.limit = sizeof(std::uint64_t) - 1;

    sregs.cr0 = 0x1; // CR0.PE only, matching Cloud Hypervisor's PVH entry state.
    sregs.cr4 = 0;
    sregs.efer = 0; // No long mode.

    if (::ioctl(m_vcpuFd, KVM_SET_SREGS, &sregs) < 0)
        throwErrno("KVM_SET_SREGS");

    kvm_regs regs {};
    regs.rflags = 0x2; // Bit 1 is reserved and must be set.
    regs.rip = entryPoint;
    regs.rbx = bootInfoAddress; // PVH: %ebx -> hvm_start_info.
    if (::ioctl(m_vcpuFd, KVM_SET_REGS, &regs) < 0)
        throwErrno("KVM_SET_REGS");
}

void KvmVcpu::setMultiprocessorState(std::uint32_t state)
{
    kvm_mp_state mpState {
        .mp_state = state,
    };
    if (::ioctl(m_vcpuFd, KVM_SET_MP_STATE, &mpState) < 0)
        throwErrno("KVM_SET_MP_STATE");
}

std::uint64_t KvmVcpu::instructionPointer() const
{
    kvm_regs regs {};
    if (::ioctl(m_vcpuFd, KVM_GET_REGS, &regs) < 0)
        return 0;
    return regs.rip;
}

bool KvmVcpu::interruptsEnabled() const
{
    kvm_regs regs {};
    if (::ioctl(m_vcpuFd, KVM_GET_REGS, &regs) < 0)
        return false;
    return (regs.rflags & RflagsInterruptEnable) != 0;
}

void KvmVcpu::markRunThread()
{
    std::lock_guard lock(m_runThreadMutex);
    m_runThread = ::pthread_self();
    m_runThreadValid = true;
}

void KvmVcpu::clearRunThread()
{
    std::lock_guard lock(m_runThreadMutex);
    m_runThreadValid = false;
}

void KvmVcpu::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    if (m_run)
        m_run->immediate_exit = 1;

    pthread_t runThread {};
    {
        std::lock_guard lock(m_runThreadMutex);
        if (!m_runThreadValid)
            return;
        runThread = m_runThread;
    }
    ::pthread_kill(runThread, KvmKickSignal);
}

void KvmVcpu::run()
{
    markRunThread();
    struct RunThreadGuard {
        KvmVcpu& vcpu;
        ~RunThreadGuard() { vcpu.clearRunThread(); }
    } guard { *this };

    for (;;) {
        if (m_stopRequested.load(std::memory_order_acquire))
            return;

        if (::ioctl(m_vcpuFd, KVM_RUN, 0) < 0) {
            if (errno == EINTR || errno == EAGAIN) {
                if (m_stopRequested.load(std::memory_order_acquire))
                    return;
                if (errno == EAGAIN) {
                    if (m_hypervisor)
                        m_hypervisor->waitForInterrupt();
                    else
                        std::this_thread::yield();
                }
                continue;
            }
            throwErrno("KVM_RUN");
        }

        if (m_stopRequested.load(std::memory_order_acquire))
            return;

        if (traceEnabled()) {
            if (m_run->exit_reason == KVM_EXIT_MMIO) {
                trace("[trace] vcpu={} MMIO {} addr={:#x} len={} rip={:#x}\n",
                    m_id, m_run->mmio.is_write ? "write" : "read",
                    m_run->mmio.phys_addr, m_run->mmio.len, instructionPointer());
            } else {
                trace("[trace] vcpu={} exit={} rip={:#x}\n", m_id, m_run->exit_reason, instructionPointer());
            }
        }

        switch (m_run->exit_reason) {
        case KVM_EXIT_IO: {
            auto* page = reinterpret_cast<std::uint8_t*>(m_run);
            std::uint8_t* data = page + m_run->io.data_offset;
            for (std::uint32_t i = 0; i < m_run->io.count; ++i) {
                std::uint8_t* slot = data + i * m_run->io.size;
                if (m_run->io.direction == KVM_EXIT_IO_OUT) {
                    std::uint32_t value = 0;
                    std::memcpy(&value, slot, m_run->io.size);
                    if (traceEnabled())
                        trace("[trace] vcpu={} IO out port={:#x} size={} count={} value={:#x} rip={:#x}\n",
                            m_id, m_run->io.port, m_run->io.size, m_run->io.count, value, instructionPointer());
                    m_io.ioWrite(m_run->io.port, m_run->io.size, value);
                } else {
                    std::uint32_t value = m_io.ioRead(m_run->io.port, m_run->io.size);
                    std::memcpy(slot, &value, m_run->io.size);
                    if (traceEnabled())
                        trace("[trace] vcpu={} IO in port={:#x} size={} count={} value={:#x} rip={:#x}\n",
                            m_id, m_run->io.port, m_run->io.size, m_run->io.count, value, instructionPointer());
                }
            }
            break;
        }
        case KVM_EXIT_MMIO: {
            std::uint64_t value = 0;
            if (m_run->mmio.is_write) {
                std::memcpy(&value, m_run->mmio.data, m_run->mmio.len);
                if (!m_io.mmioWrite(m_run->mmio.phys_addr, m_run->mmio.len, value)) {
                    // Unhandled MMIO write (e.g. read-only firmware flash
                    // probe) is dropped.
                }
            } else {
                if (!m_io.mmioRead(m_run->mmio.phys_addr, m_run->mmio.len, value))
                    value = ~std::uint64_t { 0 }; // Absent device reads as all-ones.
                std::memcpy(m_run->mmio.data, &value, m_run->mmio.len);
            }
            break;
        }
        case KVM_EXIT_HLT:
            if (!m_hypervisor || !interruptsEnabled())
                return;
            m_hypervisor->waitForInterrupt();
            break;
        case KVM_EXIT_IOAPIC_EOI:
            break;
        case KVM_EXIT_SHUTDOWN:
            throw std::runtime_error("guest entered shutdown state (triple fault) at rip "
                + std::to_string(instructionPointer()));
        case KVM_EXIT_FAIL_ENTRY:
            throw std::runtime_error("KVM_EXIT_FAIL_ENTRY, hardware_entry_failure_reason="
                + std::to_string(m_run->fail_entry.hardware_entry_failure_reason));
        case KVM_EXIT_INTERNAL_ERROR:
            throw std::runtime_error("KVM_EXIT_INTERNAL_ERROR, suberror="
                + std::to_string(m_run->internal.suberror));
        default:
            throw std::runtime_error("unhandled KVM exit reason " + std::to_string(m_run->exit_reason)
                + " at rip " + std::to_string(instructionPointer()));
        }
    }
}

} // namespace tinyvmm
