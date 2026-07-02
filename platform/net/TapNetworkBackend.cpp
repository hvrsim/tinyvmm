#include "platform/net/TapNetworkBackend.h"

#include "platform/Logging.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <unistd.h>

namespace tinyvmm {

namespace {

    constexpr std::uint16_t VnetHeaderSize = 12;

    [[noreturn]] void throwErrno(const char* what)
    {
        throw std::system_error(errno, std::generic_category(), what);
    }

    // Opens one TAP queue on /dev/net/tun and configures the vnet header and
    // offloads. When multiQueue is set the queue joins an IFF_MULTI_QUEUE
    // interface; resolvedName receives the kernel-assigned interface name.
    [[nodiscard]] int openTapQueue(const std::string& interfaceName, bool multiQueue, std::string& resolvedName)
    {
        const int fd = ::open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            throwErrno("open(/dev/net/tun)");

        ifreq request {};
        request.ifr_flags = IFF_TAP | IFF_NO_PI | IFF_VNET_HDR;
        if (multiQueue)
            request.ifr_flags |= IFF_MULTI_QUEUE;
        if (!interfaceName.empty()) {
            if (interfaceName.size() >= IFNAMSIZ) {
                ::close(fd);
                throw std::runtime_error("TAP interface name is too long: " + interfaceName);
            }
            std::memcpy(request.ifr_name, interfaceName.data(), interfaceName.size());
        }

        const auto fail = [&](const char* what) {
            const int savedErrno = errno;
            ::close(fd);
            throw std::system_error(savedErrno, std::generic_category(), what);
        };

        if (::ioctl(fd, TUNSETIFF, &request) < 0)
            fail("TUNSETIFF");

        int vnetHeaderSize = VnetHeaderSize;
        if (::ioctl(fd, TUNSETVNETHDRSZ, &vnetHeaderSize) < 0)
            fail("TUNSETVNETHDRSZ");

        const unsigned int offloads = TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6 | TUN_F_TSO_ECN;
        if (::ioctl(fd, TUNSETOFFLOAD, offloads) < 0)
            fail("TUNSETOFFLOAD");

        resolvedName = request.ifr_name;
        return fd;
    }

    class TapNetworkBackend final : public NetworkBackend {
    public:
        TapNetworkBackend(int fd, std::string name)
            : m_name(std::move(name))
            , m_fd(fd)
        {
        }

        ~TapNetworkBackend() override
        {
            if (m_fd >= 0)
                ::close(m_fd);
        }

        [[nodiscard]] std::string_view name() const override { return m_name; }
        [[nodiscard]] std::uint16_t virtioNetHeaderSize() const override { return VnetHeaderSize; }

        [[nodiscard]] NetworkNativeHandle pollHandle() const override { return m_fd; }
        [[nodiscard]] bool supportsKernelOffload() const override { return true; }
        [[nodiscard]] bool supportsVirtioNetOffloads() const override { return true; }

        void waitReadable(int timeoutMilliseconds) override
        {
            pollfd descriptor {
                .fd = m_fd,
                .events = POLLIN,
                .revents = 0,
            };
            int result = 0;
            do {
                result = ::poll(&descriptor, 1, timeoutMilliseconds);
            } while (result < 0 && errno == EINTR);
        }

        void setQueueActive(bool active) override
        {
            // Best-effort: detaching a queue stops the kernel hashing flows to it.
            // Queue 0 is never detached, so a transient failure is non-fatal.
            ifreq request {};
            request.ifr_flags = static_cast<short>(active ? IFF_ATTACH_QUEUE : IFF_DETACH_QUEUE);
            static_cast<void>(::ioctl(m_fd, TUNSETQUEUE, &request));
        }

        std::size_t read(std::span<std::uint8_t> packet) override
        {
            ssize_t result = 0;
            do {
                result = ::read(m_fd, packet.data(), packet.size());
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EIO || errno == ENETDOWN || errno == ENXIO)
                    return 0;
                throwErrno("read(TAP)");
            }
            return static_cast<std::size_t>(result);
        }

        bool write(std::span<const std::uint8_t> packet) override
        {
            ssize_t result = 0;
            do {
                result = ::write(m_fd, packet.data(), packet.size());
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINVAL || errno == EMSGSIZE
                    || errno == ENOBUFS || errno == EIO || errno == ENETDOWN || errno == ENXIO)
                    return false;
                throwErrno("write(TAP)");
            }
            return static_cast<std::size_t>(result) == packet.size();
        }

        std::size_t readv(std::span<const NetSegment> segments) override
        {
            const int count = buildIovecs(segments);
            ssize_t result = 0;
            do {
                result = ::readv(m_fd, iovecStorage(), count);
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EIO || errno == ENETDOWN || errno == ENXIO)
                    return 0;
                throwErrno("readv(TAP)");
            }
            return static_cast<std::size_t>(result);
        }

        bool writev(std::span<const NetSegment> segments) override
        {
            std::size_t total = 0;
            for (const NetSegment& segment : segments)
                total += segment.size;
            const int count = buildIovecs(segments);
            ssize_t result = 0;
            do {
                result = ::writev(m_fd, iovecStorage(), count);
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINVAL || errno == EMSGSIZE
                    || errno == ENOBUFS || errno == EIO || errno == ENETDOWN || errno == ENXIO)
                    return false;
                throwErrno("writev(TAP)");
            }
            return static_cast<std::size_t>(result) == total;
        }

    private:
        // A frame's iovecs are built into a thread-local buffer (reused, never
        // allocated on the I/O path) and capped at IOV_MAX entries.
        [[nodiscard]] static iovec* iovecStorage()
        {
            static thread_local std::array<iovec, IovecCapacity> storage;
            return storage.data();
        }

        [[nodiscard]] static int buildIovecs(std::span<const NetSegment> segments)
        {
            iovec* iov = iovecStorage();
            const std::size_t count = std::min<std::size_t>(segments.size(), IovecCapacity);
            for (std::size_t i = 0; i < count; ++i) {
                iov[i].iov_base = segments[i].data;
                iov[i].iov_len = segments[i].size;
            }
            return static_cast<int>(count);
        }

        static constexpr std::size_t IovecCapacity = 1024; // <= IOV_MAX.

        std::string m_name;
        int m_fd { -1 };
    };

} // namespace

std::vector<std::unique_ptr<NetworkBackend>> createTapNetworkBackends(std::string_view interfaceName, std::uint16_t queueCount)
{
    const std::uint16_t count = queueCount == 0 ? 1 : queueCount;
    std::vector<std::unique_ptr<NetworkBackend>> backends;
    backends.reserve(count);
    std::string name(interfaceName);

    bool multiQueue = count > 1;
    if (multiQueue) {
        // The first queue both validates multiqueue support and resolves the
        // interface name the remaining queues attach to. A single-queue TAP
        // rejects IFF_MULTI_QUEUE with EINVAL, so degrade gracefully instead of
        // failing the whole VM.
        try {
            std::string resolved;
            const int fd = openTapQueue(name, true, resolved);
            backends.push_back(std::make_unique<TapNetworkBackend>(fd, resolved));
            name = resolved;
        } catch (const std::system_error& error) {
            if (error.code().value() != EINVAL)
                throw;
            // Fall back to a single queue when the TAP was created without
            // IFF_MULTI_QUEUE, instead of failing the whole VM.
            logWarning("virtio-net: TAP {} is not multiqueue-capable; using a single queue "
                       "(recreate it with 'multi_queue' for per-core queues)",
                interfaceName);
            multiQueue = false;
        }
    }

    if (!multiQueue) {
        std::string resolved;
        const int fd = openTapQueue(name, false, resolved);
        backends.push_back(std::make_unique<TapNetworkBackend>(fd, std::move(resolved)));
        return backends;
    }

    for (std::uint16_t i = 1; i < count; ++i) {
        try {
            std::string resolved;
            const int fd = openTapQueue(name, true, resolved);
            backends.push_back(std::make_unique<TapNetworkBackend>(fd, std::move(resolved)));
        } catch (const std::system_error&) {
            break; // Use however many queues the kernel allowed.
        }
    }
    return backends;
}

} // namespace tinyvmm
