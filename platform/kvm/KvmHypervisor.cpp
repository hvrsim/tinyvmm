#include "platform/kvm/KvmHypervisor.h"

#include "core/GuestMemory.h"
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

void KvmHypervisor::mapMemory(const GuestMemory& memory)
{
    kvm_userspace_memory_region region {
        .slot = m_nextSlot++,
        .flags = 0,
        .guest_phys_addr = memory.guestBase(),
        .memory_size = memory.size(),
        .userspace_addr = reinterpret_cast<std::uint64_t>(memory.hostData()),
    };

    if (::ioctl(m_vmFd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
        throwErrno("KVM_SET_USER_MEMORY_REGION");
}

std::unique_ptr<Vcpu> KvmHypervisor::createVcpu(IoBus& ioBus)
{
    int vcpuFd = ::ioctl(m_vmFd, KVM_CREATE_VCPU, 0);
    if (vcpuFd < 0)
        throwErrno("KVM_CREATE_VCPU");

    return KvmVcpu::create(vcpuFd, m_vcpuMmapSize, ioBus);
}

} // namespace tinyvmm
