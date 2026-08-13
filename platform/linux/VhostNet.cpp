#include "platform/VhostNet.h"

#include "platform/EventNotifier.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#define VIRTIO_RING_NO_LEGACY
#include <linux/vhost.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace tinyvmm {

namespace {

    constexpr std::uint64_t SplitDescriptorSize = 16;
    constexpr std::uint64_t SplitAvailableHeaderSize = 6;
    constexpr std::uint64_t SplitUsedHeaderSize = 6;
    constexpr std::uint64_t SplitUsedElementSize = 8;
    constexpr std::uint64_t VirtioFeatureVersion1 = std::uint64_t { 1 } << 32;
    constexpr std::uint64_t VirtioFeatureRingPacked = std::uint64_t { 1 } << 34;
    constexpr std::uint64_t VirtioFeatureNotificationData = std::uint64_t { 1 } << 38;
    constexpr std::uint64_t VirtioFeatureRingReset = std::uint64_t { 1 } << 40;
    constexpr std::uint64_t VirtioNetFeatureMac = std::uint64_t { 1 } << 5;
    constexpr std::uint64_t VirtioNetFeatureStatus = std::uint64_t { 1 } << 16;
    constexpr std::uint64_t VirtioNetFeatureCtrlVq = std::uint64_t { 1 } << 17;
    constexpr std::uint64_t VirtioNetFeatureCtrlRx = std::uint64_t { 1 } << 18;
    constexpr std::uint64_t VirtioNetFeatureCtrlVlan = std::uint64_t { 1 } << 19;
    constexpr std::uint64_t VirtioNetFeatureGuestAnnounce = std::uint64_t { 1 } << 21;
    constexpr std::uint64_t VirtioNetFeatureMq = std::uint64_t { 1 } << 22;
    constexpr std::uint64_t VirtioNetFeatureCtrlMacAddress = std::uint64_t { 1 } << 23;

    [[noreturn]] void throwErrno(const char* what)
    {
        throw std::system_error(errno, std::generic_category(), what);
    }

    class UniqueFd {
    public:
        UniqueFd() = default;

        explicit UniqueFd(int fd)
            : m_fd(fd)
        {
        }

        ~UniqueFd()
        {
            if (m_fd >= 0)
                ::close(m_fd);
        }

        UniqueFd(const UniqueFd&) = delete;
        UniqueFd& operator=(const UniqueFd&) = delete;

        UniqueFd(UniqueFd&& other) noexcept
            : m_fd(std::exchange(other.m_fd, -1))
        {
        }

        UniqueFd& operator=(UniqueFd&& other) noexcept
        {
            if (this == &other)
                return *this;
            if (m_fd >= 0)
                ::close(m_fd);
            m_fd = std::exchange(other.m_fd, -1);
            return *this;
        }

        [[nodiscard]] int get() const { return m_fd; }
        [[nodiscard]] explicit operator bool() const { return m_fd >= 0; }

        [[nodiscard]] int release()
        {
            return std::exchange(m_fd, -1);
        }

    private:
        int m_fd { -1 };
    };

    [[nodiscard]] int asFd(NetworkNativeHandle handle)
    {
        if (handle < 0 || handle > std::numeric_limits<int>::max())
            return -1;
        return static_cast<int>(handle);
    }

    [[nodiscard]] int asFd(const EventNotifier& notifier)
    {
        const std::intptr_t handle = notifier.nativeHandle();
        if (handle < 0 || handle > std::numeric_limits<int>::max())
            return -1;
        return static_cast<int>(handle);
    }

    void checkedIoctl(int fd, unsigned long request, void* arg, const char* what)
    {
        if (::ioctl(fd, request, arg) < 0)
            throwErrno(what);
    }

    [[nodiscard]] std::uint64_t userAddress(std::span<std::uint8_t> ram, std::uint64_t guestAddress, std::uint64_t size)
    {
        if (guestAddress > ram.size() || size > ram.size() - guestAddress)
            throw std::runtime_error("vhost-net ring lies outside guest RAM");
        return reinterpret_cast<std::uint64_t>(ram.data() + guestAddress);
    }

    class LinuxVhostNetAccelerator final : public VhostNetAccelerator {
    public:
        explicit LinuxVhostNetAccelerator(const VhostNetConfig& config)
        {
            if (!config.events || config.queues.empty())
                throw std::runtime_error("vhost-net requires eventfd support and at least one queue");
            if ((config.features & VirtioFeatureRingPacked) != 0)
                throw std::runtime_error("vhost-net packed ring offload is not wired");

            UniqueFd fd(::open("/dev/vhost-net", O_RDWR | O_CLOEXEC));
            if (!fd)
                throwErrno("open(/dev/vhost-net)");

            checkedIoctl(fd.get(), VHOST_SET_OWNER, nullptr, "VHOST_SET_OWNER");
            setMemoryTable(fd.get(), config.guestRam);
            setFeatures(fd.get(), config.features);

            for (const VhostNetQueueConfig& queue : config.queues)
                configureQueue(fd.get(), config, queue);

            for (const std::unique_ptr<EventNotifier>& kick : m_kicks)
                static_cast<void>(kick->signal());

            m_fd = std::move(fd);
        }

        ~LinuxVhostNetAccelerator() override = default;

        void shutdown() override
        {
            m_ioevents.clear();
            m_irqevents.clear();
            m_kicks.clear();
            m_calls.clear();
            m_fd = UniqueFd {};
        }

    private:
        void setMemoryTable(int fd, std::span<std::uint8_t> ram)
        {
            std::vector<std::uint8_t> storage(sizeof(vhost_memory) + sizeof(vhost_memory_region));
            auto* memory = reinterpret_cast<vhost_memory*>(storage.data());
            memory->nregions = 1;
            memory->padding = 0;
            memory->regions[0] = {
                .guest_phys_addr = 0,
                .memory_size = ram.size(),
                .userspace_addr = reinterpret_cast<std::uint64_t>(ram.data()),
                .flags_padding = 0,
            };
            checkedIoctl(fd, VHOST_SET_MEM_TABLE, memory, "VHOST_SET_MEM_TABLE");
        }

        void setFeatures(int fd, std::uint64_t requested)
        {
            std::uint64_t supported = 0;
            checkedIoctl(fd, VHOST_GET_FEATURES, &supported, "VHOST_GET_FEATURES");
            constexpr std::uint64_t UserspaceFeatures = VirtioFeatureNotificationData | VirtioFeatureRingReset
                | VirtioNetFeatureMac | VirtioNetFeatureStatus | VirtioNetFeatureCtrlVq
                | VirtioNetFeatureCtrlRx | VirtioNetFeatureCtrlVlan | VirtioNetFeatureGuestAnnounce
                | VirtioNetFeatureMq | VirtioNetFeatureCtrlMacAddress;
            if ((requested & ~(supported | UserspaceFeatures)) != 0
                || (requested & VirtioFeatureVersion1) == 0)
                throw std::runtime_error("vhost-net does not support the negotiated virtio-net features");
            std::uint64_t features = requested & supported;
            checkedIoctl(fd, VHOST_SET_FEATURES, &features, "VHOST_SET_FEATURES");
        }

        void configureQueue(int fd, const VhostNetConfig& config, const VhostNetQueueConfig& queue)
        {
            if (queue.packed)
                throw std::runtime_error("vhost-net packed ring offload is not wired");
            const int backendFd = asFd(queue.backendHandle);
            if (backendFd < 0)
                throw std::runtime_error("vhost-net requires a TAP backend fd");

            const std::uint64_t descriptorBytes = static_cast<std::uint64_t>(queue.size) * SplitDescriptorSize;
            const std::uint64_t availableBytes = SplitAvailableHeaderSize + static_cast<std::uint64_t>(queue.size) * sizeof(std::uint16_t);
            const std::uint64_t usedBytes = SplitUsedHeaderSize + static_cast<std::uint64_t>(queue.size) * SplitUsedElementSize;

            vhost_vring_state num {
                .index = queue.index,
                .num = queue.size,
            };
            checkedIoctl(fd, VHOST_SET_VRING_NUM, &num, "VHOST_SET_VRING_NUM");

            vhost_vring_state base {
                .index = queue.index,
                .num = queue.availableIndex,
            };
            checkedIoctl(fd, VHOST_SET_VRING_BASE, &base, "VHOST_SET_VRING_BASE");

            vhost_vring_addr address {
                .index = queue.index,
                .flags = 0,
                .desc_user_addr = userAddress(config.guestRam, queue.descriptorArea, descriptorBytes),
                .used_user_addr = userAddress(config.guestRam, queue.deviceArea, usedBytes),
                .avail_user_addr = userAddress(config.guestRam, queue.driverArea, availableBytes),
                .log_guest_addr = 0,
            };
            checkedIoctl(fd, VHOST_SET_VRING_ADDR, &address, "VHOST_SET_VRING_ADDR");

            auto kick = config.events->createEventNotifier();
            auto call = config.events->createEventNotifier();
            if (!kick || !call)
                throw std::runtime_error("vhost-net could not create eventfds");

            auto ioevent = config.events->registerMmioEvent(queue.notifyAddress, 0, *kick);
            auto irqevent = config.events->registerMsiEvent(*call, queue.msiAddress, queue.msiData);
            if (!ioevent || !irqevent)
                throw std::runtime_error("vhost-net could not register ioeventfd/irqfd");

            vhost_vring_file kickFile {
                .index = queue.index,
                .fd = asFd(*kick),
            };
            checkedIoctl(fd, VHOST_SET_VRING_KICK, &kickFile, "VHOST_SET_VRING_KICK");

            vhost_vring_file callFile {
                .index = queue.index,
                .fd = asFd(*call),
            };
            checkedIoctl(fd, VHOST_SET_VRING_CALL, &callFile, "VHOST_SET_VRING_CALL");

            vhost_vring_file backend {
                .index = queue.index,
                .fd = backendFd,
            };
            checkedIoctl(fd, VHOST_NET_SET_BACKEND, &backend, "VHOST_NET_SET_BACKEND");

            m_ioevents.push_back(std::move(ioevent));
            m_irqevents.push_back(std::move(irqevent));
            m_kicks.push_back(std::move(kick));
            m_calls.push_back(std::move(call));
        }

        UniqueFd m_fd;
        std::vector<std::unique_ptr<EventNotifier>> m_kicks;
        std::vector<std::unique_ptr<EventNotifier>> m_calls;
        std::vector<std::unique_ptr<EventRegistration>> m_ioevents;
        std::vector<std::unique_ptr<EventRegistration>> m_irqevents;
    };

} // namespace

std::unique_ptr<VhostNetAccelerator> createVhostNetAccelerator(const VhostNetConfig& config)
{
    return std::make_unique<LinuxVhostNetAccelerator>(config);
}

} // namespace tinyvmm
