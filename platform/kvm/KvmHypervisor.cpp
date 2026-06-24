#include "platform/kvm/KvmHypervisor.h"

#include "core/MemoryRegion.h"
#include "platform/kvm/KvmVcpu.h"

#include <fcntl.h>
#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace tinyvmm {

namespace {

    [[noreturn]] void throwErrno(const char* what)
    {
        throw std::system_error(errno, std::generic_category(), what);
    }

} // namespace

std::unique_ptr<Hypervisor> KvmHypervisor::create()
{
    int kvmFd = ::open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (kvmFd < 0)
        throwErrno("open(/dev/kvm)");

    int apiVersion = ::ioctl(kvmFd, KVM_GET_API_VERSION, 0);
    if (apiVersion < 0) {
        ::close(kvmFd);
        throwErrno("KVM_GET_API_VERSION");
    }
    if (apiVersion != KVM_API_VERSION) {
        ::close(kvmFd);
        throw std::runtime_error("unsupported KVM API version");
    }

    int vmFd = ::ioctl(kvmFd, KVM_CREATE_VM, 0);
    if (vmFd < 0) {
        ::close(kvmFd);
        throwErrno("KVM_CREATE_VM");
    }

    int mmapSize = ::ioctl(kvmFd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (mmapSize <= 0) {
        ::close(vmFd);
        ::close(kvmFd);
        throwErrno("KVM_GET_VCPU_MMAP_SIZE");
    }

    if (::ioctl(kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_SIGNAL_MSI) <= 0) {
        ::close(vmFd);
        ::close(kvmFd);
        throw std::runtime_error("KVM does not support KVM_CAP_SIGNAL_MSI");
    }

    return std::unique_ptr<Hypervisor>(new KvmHypervisor(kvmFd, vmFd, static_cast<std::size_t>(mmapSize)));
}

KvmHypervisor::KvmHypervisor(int kvmFd, int vmFd, std::size_t vcpuMmapSize)
    : m_kvmFd(kvmFd)
    , m_vmFd(vmFd)
    , m_vcpuMmapSize(vcpuMmapSize)
{
}

KvmHypervisor::~KvmHypervisor()
{
    if (m_vmFd >= 0)
        ::close(m_vmFd);
    if (m_kvmFd >= 0)
        ::close(m_kvmFd);
}

void KvmHypervisor::createInterruptController()
{
    // In-kernel PIC + IOAPIC + LAPIC. Lets KVM deliver interrupts and handle
    // HLT/APIC accesses without userspace involvement.
    if (::ioctl(m_vmFd, KVM_CREATE_IRQCHIP, 0) < 0)
        throwErrno("KVM_CREATE_IRQCHIP");

    // In-kernel 8254 PIT, the legacy system timer the firmware programs.
    kvm_pit_config pit {};
    if (::ioctl(m_vmFd, KVM_CREATE_PIT2, &pit) < 0)
        throwErrno("KVM_CREATE_PIT2");
}

void KvmHypervisor::mapMemory(const MemoryRegion& region)
{
    kvm_userspace_memory_region kvmRegion {
        .slot = m_nextSlot++,
        .flags = static_cast<std::uint32_t>(region.readOnly ? KVM_MEM_READONLY : 0),
        .guest_phys_addr = region.guestPhysicalBase,
        .memory_size = region.size,
        .userspace_addr = reinterpret_cast<std::uint64_t>(region.hostData),
    };

    if (::ioctl(m_vmFd, KVM_SET_USER_MEMORY_REGION, &kvmRegion) < 0)
        throwErrno("KVM_SET_USER_MEMORY_REGION");
}

// Injects a message-signalled interrupt by handing KVM the address/data pair the
// guest programmed into the device's MSI-X table. With the in-kernel local APIC,
// KVM routes it straight to the destination vCPU on the next entry.
void KvmHypervisor::signalMsi(std::uint64_t address, std::uint32_t data)
{
    kvm_msi msi {
        .address_lo = static_cast<std::uint32_t>(address),
        .address_hi = static_cast<std::uint32_t>(address >> 32),
        .data = data,
        .flags = 0,
        .devid = 0,
        .pad = {},
    };

    if (::ioctl(m_vmFd, KVM_SIGNAL_MSI, &msi) < 0)
        throwErrno("KVM_SIGNAL_MSI");
}

void KvmHypervisor::setIrqLine(std::uint8_t irq, bool asserted)
{
    kvm_irq_level level {
        .irq = irq,
        .level = asserted ? 1u : 0u,
    };

    if (::ioctl(m_vmFd, KVM_IRQ_LINE, &level) < 0)
        throwErrno("KVM_IRQ_LINE");
}

// Copies the host-supported CPUID leaves into the vCPU. Without this the guest
// sees no advertised features (notably long-mode support), so attempting to
// enter long mode by setting EFER.LME faults with #GP.
void KvmHypervisor::configureCpuid(int vcpuFd)
{
    constexpr std::size_t maxEntries = 256;
    std::vector<std::uint8_t> storage(sizeof(kvm_cpuid2) + maxEntries * sizeof(kvm_cpuid_entry2));
    auto* cpuid = reinterpret_cast<kvm_cpuid2*>(storage.data());
    cpuid->nent = maxEntries;

    if (::ioctl(m_kvmFd, KVM_GET_SUPPORTED_CPUID, cpuid) < 0)
        throwErrno("KVM_GET_SUPPORTED_CPUID");
    if (::ioctl(vcpuFd, KVM_SET_CPUID2, cpuid) < 0)
        throwErrno("KVM_SET_CPUID2");
}

std::unique_ptr<Vcpu> KvmHypervisor::createVcpu(IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config)
{
    int vcpuFd = ::ioctl(m_vmFd, KVM_CREATE_VCPU, 0);
    if (vcpuFd < 0)
        throwErrno("KVM_CREATE_VCPU");

    configureCpuid(vcpuFd);

    return KvmVcpu::create(vcpuFd, m_vcpuMmapSize, ioBus, mmioBus, config);
}

} // namespace tinyvmm
