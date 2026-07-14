#include "platform/linux/KvmHypervisor.h"

#include "platform/Logging.h"
#include "platform/MemoryRegion.h"
#include "platform/linux/IoUring.h"
#include "platform/linux/KvmVcpu.h"

#include <fcntl.h>
#include <linux/kvm.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <functional>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <vector>

// CPUID programming and the in-kernel i8259/IOAPIC + PIT interrupt controller
// set up here are x86-64 specific; an AArch64 host would use a GICv3 instead.
#if !defined(__x86_64__)
#error "platform/linux/KvmHypervisor.cpp implements the x86-64 KVM backend; no AArch64 backend yet"
#endif

namespace tinyvmm {

namespace {

    [[noreturn]] void throwErrno(const char* what)
    {
        throw std::system_error(errno, std::generic_category(), what);
    }

    [[nodiscard]] int eventFd(const EventNotifier& notifier)
    {
        const std::intptr_t handle = notifier.nativeHandle();
        if (handle < 0 || handle > std::numeric_limits<int>::max())
            return -1;
        return static_cast<int>(handle);
    }

    class KvmEventNotifier final : public EventNotifier {
    public:
        KvmEventNotifier()
        {
            m_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (m_fd < 0)
                throwErrno("eventfd");
        }

        ~KvmEventNotifier() override
        {
            if (m_fd >= 0)
                ::close(m_fd);
        }

        [[nodiscard]] std::intptr_t nativeHandle() const override { return m_fd; }

        bool signal() override
        {
            const std::uint64_t value = 1;
            ssize_t result = 0;
            do {
                result = ::write(m_fd, &value, sizeof(value));
            } while (result < 0 && errno == EINTR);
            return result == sizeof(value) || (result < 0 && errno == EAGAIN);
        }

    private:
        int m_fd { -1 };
    };

    class FunctionEventRegistration final : public EventRegistration {
    public:
        explicit FunctionEventRegistration(std::function<void()> unregister)
            : m_unregister(std::move(unregister))
        {
        }

        ~FunctionEventRegistration() override
        {
            if (m_unregister)
                m_unregister();
        }

        void dismiss() override
        {
            m_unregister = {};
        }

    private:
        std::function<void()> m_unregister;
    };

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
    if (::ioctl(kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_IRQCHIP) <= 0) {
        ::close(vmFd);
        ::close(kvmFd);
        throw std::runtime_error("KVM does not support KVM_CAP_IRQCHIP");
    }
    if (::ioctl(kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_PIT2) <= 0) {
        ::close(vmFd);
        ::close(kvmFd);
        throw std::runtime_error("KVM does not support KVM_CAP_PIT2");
    }
    if (::ioctl(kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_MP_STATE) <= 0) {
        ::close(vmFd);
        ::close(kvmFd);
        throw std::runtime_error("KVM does not support KVM_CAP_MP_STATE");
    }

    return std::unique_ptr<Hypervisor>(new KvmHypervisor(kvmFd, vmFd, static_cast<std::size_t>(mmapSize)));
}

std::unique_ptr<Hypervisor> createHostHypervisor(std::uint32_t cpuCount)
{
    static_cast<void>(cpuCount);
    return KvmHypervisor::create();
}

KvmHypervisor::KvmHypervisor(int kvmFd, int vmFd, std::size_t vcpuMmapSize)
    : m_kvmFd(kvmFd)
    , m_vmFd(vmFd)
    , m_vcpuMmapSize(vcpuMmapSize)
{
    m_irqfdSupported = ::ioctl(m_kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_IRQFD) > 0
        && ::ioctl(m_kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_IRQ_ROUTING) > 0;
    m_ioeventfdSupported = ::ioctl(m_kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_IOEVENTFD) > 0;
    m_ioeventfdAnyLength = ::ioctl(m_kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_IOEVENTFD_ANY_LENGTH) > 0
        || ::ioctl(m_kvmFd, KVM_CHECK_EXTENSION, KVM_CAP_IOEVENTFD_NO_LENGTH) > 0;
    logInfo("platform/linux: accelerators io_uring={} ioeventfd={} irqfd={}",
        IoUring::available() ? "enabled" : "unavailable",
        m_ioeventfdSupported ? "enabled" : "unavailable",
        m_irqfdSupported ? "enabled" : "unavailable");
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
    if (m_interruptControllerEnabled)
        return;

    if (::ioctl(m_vmFd, KVM_CREATE_IRQCHIP, 0) < 0)
        throwErrno("KVM_CREATE_IRQCHIP");

    kvm_pit_config pit {};
    pit.flags = KVM_PIT_SPEAKER_DUMMY;
    if (::ioctl(m_vmFd, KVM_CREATE_PIT2, &pit) < 0)
        throwErrno("KVM_CREATE_PIT2");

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

    {
        std::lock_guard lock(m_vmIoctlMutex);
        if (::ioctl(m_vmFd, KVM_SIGNAL_MSI, &msi) < 0)
            throwErrno("KVM_SIGNAL_MSI");
    }

    notifyInterrupt();
}

void KvmHypervisor::setIrqLine(std::uint8_t irq, bool asserted)
{
    kvm_irq_level level {
        .irq = irq,
        .level = asserted ? 1u : 0u,
    };

    {
        std::lock_guard lock(m_vmIoctlMutex);
        if (::ioctl(m_vmFd, KVM_IRQ_LINE, &level) < 0)
            throwErrno("KVM_IRQ_LINE");
    }

    if (asserted)
        notifyInterrupt();
}

std::unique_ptr<EventNotifier> KvmHypervisor::createEventNotifier()
{
    return std::make_unique<KvmEventNotifier>();
}

std::unique_ptr<EventRegistration> KvmHypervisor::registerMmioEvent(std::uint64_t address, std::uint32_t length, EventNotifier& notifier)
{
    if (!m_ioeventfdSupported)
        return nullptr;
    const int fd = eventFd(notifier);
    if (fd < 0)
        return nullptr;

    const std::uint32_t eventLength = m_ioeventfdAnyLength ? 0 : length;
    if (eventLength == 0 && !m_ioeventfdAnyLength)
        return nullptr;

    kvm_ioeventfd event {
        .datamatch = 0,
        .addr = address,
        .len = eventLength,
        .fd = fd,
        .flags = 0,
        .pad = {},
    };

    {
        std::lock_guard lock(m_vmIoctlMutex);
        if (::ioctl(m_vmFd, KVM_IOEVENTFD, &event) < 0)
            return nullptr;
    }

    return std::make_unique<FunctionEventRegistration>(
        [this, address, eventLength, fd] { unregisterMmioEvent(address, eventLength, fd); });
}

std::unique_ptr<EventRegistration> KvmHypervisor::registerMsiEvent(EventNotifier& notifier, std::uint64_t address, std::uint32_t data)
{
    if (!m_irqfdSupported)
        return nullptr;
    const int fd = eventFd(notifier);
    if (fd < 0)
        return nullptr;

    const std::uint32_t gsi = addMsiRoute(address, data);
    kvm_irqfd irqfd {
        .fd = static_cast<std::uint32_t>(fd),
        .gsi = gsi,
        .flags = 0,
        .resamplefd = 0,
        .pad = {},
    };

    {
        std::lock_guard lock(m_vmIoctlMutex);
        if (::ioctl(m_vmFd, KVM_IRQFD, &irqfd) < 0) {
            removeMsiRoute(gsi);
            return nullptr;
        }
    }

    return std::make_unique<FunctionEventRegistration>(
        [this, gsi, fd] { unregisterMsiEvent(gsi, fd); });
}

void KvmHypervisor::unregisterMmioEvent(std::uint64_t address, std::uint32_t length, int fd)
{
    kvm_ioeventfd event {
        .datamatch = 0,
        .addr = address,
        .len = length,
        .fd = fd,
        .flags = KVM_IOEVENTFD_FLAG_DEASSIGN,
        .pad = {},
    };

    std::lock_guard lock(m_vmIoctlMutex);
    static_cast<void>(::ioctl(m_vmFd, KVM_IOEVENTFD, &event));
}

void KvmHypervisor::unregisterMsiEvent(std::uint32_t gsi, int fd)
{
    kvm_irqfd irqfd {
        .fd = static_cast<std::uint32_t>(fd),
        .gsi = gsi,
        .flags = KVM_IRQFD_FLAG_DEASSIGN,
        .resamplefd = 0,
        .pad = {},
    };

    {
        std::lock_guard lock(m_vmIoctlMutex);
        static_cast<void>(::ioctl(m_vmFd, KVM_IRQFD, &irqfd));
    }
    removeMsiRoute(gsi);
}

std::uint32_t KvmHypervisor::addMsiRoute(std::uint64_t address, std::uint32_t data)
{
    std::lock_guard lock(m_irqRouteMutex);
    const std::uint32_t gsi = m_nextMsiGsi++;
    kvm_irq_routing_entry route {};
    route.gsi = gsi;
    route.type = KVM_IRQ_ROUTING_MSI;
    route.flags = 0;
    route.u.msi.address_lo = static_cast<std::uint32_t>(address);
    route.u.msi.address_hi = static_cast<std::uint32_t>(address >> 32);
    route.u.msi.data = data;
    route.u.msi.devid = 0;
    m_msiRoutes.push_back(route);
    if (!applyIrqRoutesLocked()) {
        m_msiRoutes.pop_back();
        throw std::runtime_error("KVM_SET_GSI_ROUTING");
    }
    return gsi;
}

void KvmHypervisor::removeMsiRoute(std::uint32_t gsi)
{
    std::lock_guard lock(m_irqRouteMutex);
    const auto end = std::remove_if(m_msiRoutes.begin(), m_msiRoutes.end(),
        [gsi](const kvm_irq_routing_entry& route) { return route.gsi == gsi; });
    if (end == m_msiRoutes.end())
        return;
    m_msiRoutes.erase(end, m_msiRoutes.end());
    static_cast<void>(applyIrqRoutesLocked());
}

bool KvmHypervisor::applyIrqRoutesLocked()
{
    std::vector<kvm_irq_routing_entry> routes;
    routes.reserve(40 + m_msiRoutes.size());

    const auto addIrqchip = [&routes](std::uint32_t gsi, std::uint32_t irqchip, std::uint32_t pin) {
        kvm_irq_routing_entry route {};
        route.gsi = gsi;
        route.type = KVM_IRQ_ROUTING_IRQCHIP;
        route.u.irqchip.irqchip = irqchip;
        route.u.irqchip.pin = pin;
        routes.push_back(route);
    };

    for (std::uint32_t gsi = 0; gsi < 16; ++gsi) {
        addIrqchip(gsi, gsi < 8 ? KVM_IRQCHIP_PIC_MASTER : KVM_IRQCHIP_PIC_SLAVE, gsi < 8 ? gsi : gsi - 8);
        addIrqchip(gsi, KVM_IRQCHIP_IOAPIC, gsi);
    }
    for (std::uint32_t gsi = 16; gsi < 24; ++gsi)
        addIrqchip(gsi, KVM_IRQCHIP_IOAPIC, gsi);

    routes.insert(routes.end(), m_msiRoutes.begin(), m_msiRoutes.end());

    const std::size_t bytes = sizeof(kvm_irq_routing)
        + routes.size() * sizeof(kvm_irq_routing_entry);
    std::vector<std::uint8_t> storage(bytes);
    auto* routing = reinterpret_cast<kvm_irq_routing*>(storage.data());
    routing->nr = static_cast<std::uint32_t>(routes.size());
    routing->flags = 0;
    std::memcpy(routing->entries, routes.data(), routes.size() * sizeof(kvm_irq_routing_entry));

    std::lock_guard vmLock(m_vmIoctlMutex);
    return ::ioctl(m_vmFd, KVM_SET_GSI_ROUTING, routing) == 0;
}

void KvmHypervisor::waitForInterrupt()
{
    std::unique_lock<std::mutex> lock(m_interruptMutex);
    m_interruptWaiters.fetch_add(1, std::memory_order_acq_rel);
    m_interruptCondition.wait_for(lock, std::chrono::milliseconds(100));
    m_interruptWaiters.fetch_sub(1, std::memory_order_acq_rel);
}

void KvmHypervisor::notifyInterrupt()
{
    // Only a halted vCPU blocks here, so skip the broadcast (taken on every
    // injected interrupt) when nothing is waiting -- the common case under load.
    if (m_interruptWaiters.load(std::memory_order_acquire) != 0)
        m_interruptCondition.notify_all();
}

namespace {

    [[nodiscard]] std::uint32_t topologyShift(std::uint32_t cpuCount)
    {
        std::uint32_t shift = 0;
        std::uint32_t capacity = 1;
        while (capacity < cpuCount) {
            ++shift;
            capacity <<= 1;
        }
        return shift;
    }

    void configureLeaf1(kvm_cpuid_entry2& entry, std::uint32_t vcpuId, std::uint32_t vcpuCount)
    {
        const std::uint32_t logicalProcessors = std::min<std::uint32_t>(vcpuCount, MaxVcpuCount);
        entry.ebx = (entry.ebx & 0x0000ffffu)
            | ((logicalProcessors & 0xffu) << 16)
            | ((vcpuId & 0xffu) << 24);
        if (vcpuCount > 1)
            entry.edx |= 1u << 28; // HTT: CPUID leaf 1 EBX[23:16] is valid.
    }

    void configureTopologyLeaf(kvm_cpuid_entry2& entry, std::uint32_t vcpuId, std::uint32_t vcpuCount)
    {
        switch (entry.index) {
        case 0:
            entry.eax = 0;
            entry.ebx = 1;
            entry.ecx = entry.index | (1u << 8); // SMT level, one thread per core.
            entry.edx = vcpuId;
            break;
        case 1:
            entry.eax = topologyShift(vcpuCount);
            entry.ebx = vcpuCount;
            entry.ecx = entry.index | (2u << 8); // Core level.
            entry.edx = vcpuId;
            break;
        default:
            entry.eax = 0;
            entry.ebx = 0;
            entry.ecx = entry.index;
            entry.edx = vcpuId;
            break;
        }
    }

} // namespace

// Copies the host-supported CPUID leaves into the vCPU. Without this the guest
// sees no advertised features (notably long-mode support), so attempting to
// enter long mode by setting EFER.LME faults with #GP.
void KvmHypervisor::configureCpuid(int vcpuFd, std::uint32_t vcpuId, std::uint32_t vcpuCount)
{
    constexpr std::size_t maxEntries = 256;
    std::vector<std::uint8_t> storage(sizeof(kvm_cpuid2) + maxEntries * sizeof(kvm_cpuid_entry2));
    auto* cpuid = reinterpret_cast<kvm_cpuid2*>(storage.data());
    cpuid->nent = maxEntries;

    if (::ioctl(m_kvmFd, KVM_GET_SUPPORTED_CPUID, cpuid) < 0)
        throwErrno("KVM_GET_SUPPORTED_CPUID");

    for (std::uint32_t i = 0; i < cpuid->nent; ++i) {
        kvm_cpuid_entry2& entry = cpuid->entries[i];
        if (entry.function == 0x1)
            configureLeaf1(entry, vcpuId, vcpuCount);
        else if (entry.function == 0xb || entry.function == 0x1f)
            configureTopologyLeaf(entry, vcpuId, vcpuCount);
    }

    if (::ioctl(vcpuFd, KVM_SET_CPUID2, cpuid) < 0)
        throwErrno("KVM_SET_CPUID2");
}

std::unique_ptr<Vcpu> KvmHypervisor::createVcpu(std::uint32_t id, GuestIoDispatcher& io, const VcpuConfig& config)
{
    int vcpuFd = ::ioctl(m_vmFd, KVM_CREATE_VCPU, static_cast<unsigned long>(id));
    if (vcpuFd < 0)
        throwErrno("KVM_CREATE_VCPU");

    configureCpuid(vcpuFd, id, config.cpuCount);

    return KvmVcpu::create(id, vcpuFd, m_vcpuMmapSize, io, config, this);
}

} // namespace tinyvmm
