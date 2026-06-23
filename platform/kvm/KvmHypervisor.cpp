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

std::unique_ptr<Vcpu> KvmHypervisor::createVcpu(IoBus& ioBus, const VcpuConfig& config)
{
    int vcpuFd = ::ioctl(m_vmFd, KVM_CREATE_VCPU, 0);
    if (vcpuFd < 0)
        throwErrno("KVM_CREATE_VCPU");

    return KvmVcpu::create(vcpuFd, m_vcpuMmapSize, ioBus, config);
}

} // namespace tinyvmm
