#include "platform/kvm/KvmHypervisor.h"

#include "core/IoBus.h"
#include "core/MemoryRegion.h"
#include "core/MmioBus.h"
#include "platform/kvm/KvmVcpu.h"

#include <fcntl.h>
#include <linux/kvm.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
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
    if (::ioctl(kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_SPLIT_IRQCHIP) <= 0) {
        ::close(vmFd);
        ::close(kvmFd);
        throw std::runtime_error("KVM does not support KVM_CAP_SPLIT_IRQCHIP");
    }

    return std::unique_ptr<Hypervisor>(new KvmHypervisor(kvmFd, vmFd, static_cast<std::size_t>(mmapSize)));
}

KvmHypervisor::KvmHypervisor(int kvmFd, int vmFd, std::size_t vcpuMmapSize)
    : m_kvmFd(kvmFd)
    , m_vmFd(vmFd)
    , m_vcpuMmapSize(vcpuMmapSize)
    , m_ioApic(*this)
    , m_pit(*this)
{
}

KvmHypervisor::~KvmHypervisor()
{
    m_pit.stop();
    if (m_vmFd >= 0)
        ::close(m_vmFd);
    if (m_kvmFd >= 0)
        ::close(m_kvmFd);
}

void KvmHypervisor::createInterruptController()
{
    // Split irqchip keeps KVM's in-kernel local APIC but leaves the I/O APIC and
    // PIT in userspace. This mirrors cloud-hypervisor's split mode and lets KVM
    // exercise the same custom PIT/IOAPIC path that WHPX needs.
    kvm_enable_cap cap {};
    cap.cap = KVM_CAP_SPLIT_IRQCHIP;
    cap.args[0] = WhpxIoApic::RedirectionEntryCount;
    if (::ioctl(m_vmFd, KVM_ENABLE_CAP, &cap) < 0)
        throwErrno("KVM_ENABLE_CAP(KVM_CAP_SPLIT_IRQCHIP)");
    m_interruptControllerEnabled = true;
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

    {
        std::lock_guard<std::mutex> lock(m_interruptMutex);
        m_interruptPending = true;
    }
    m_interruptCondition.notify_one();
}

void KvmHypervisor::setIrqLine(std::uint8_t irq, bool asserted)
{
    // Match the ACPI MADT ISA source override: IRQ0 is wired to I/O APIC pin 2,
    // while other ISA lines are identity-mapped.
    const std::uint8_t gsi = (irq == 0) ? 2 : irq;
    m_ioApic.setIrqLine(gsi, asserted);
}

void KvmHypervisor::waitForInterrupt()
{
    std::unique_lock<std::mutex> lock(m_interruptMutex);
    m_interruptCondition.wait_for(lock, std::chrono::milliseconds(100), [this] { return m_interruptPending; });
    m_interruptPending = false;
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

    if (m_interruptControllerEnabled && !m_devicesRegistered) {
        mmioBus.registerDevice(WhpxIoApic::BaseAddress, WhpxIoApic::WindowSize, m_ioApic);
        ioBus.registerDevice(WhpxPit::BasePort, WhpxPit::LastPort, m_pit);
        ioBus.registerDevice(WhpxPit::SpeakerPort, WhpxPit::SpeakerPort, m_pit);
        m_devicesRegistered = true;
    }

    return KvmVcpu::create(vcpuFd, m_vcpuMmapSize, ioBus, mmioBus, config, this);
}

} // namespace tinyvmm
