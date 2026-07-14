#include "platform/TapNetworkBackend.h"

#include "platform/Logging.h"
#include "platform/linux/IoUring.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <poll.h>
#include <sys/eventfd.h>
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

    [[noreturn]] void throwError(int error, const char* what)
    {
        throw std::system_error(error, std::generic_category(), what);
    }

    [[nodiscard]] bool isReadTransient(int error)
    {
        return error == EAGAIN || error == EWOULDBLOCK || error == EBADF || error == ECANCELED
            || error == EIO || error == ENETDOWN || error == ENXIO;
    }

    [[nodiscard]] bool isWriteDrop(int error)
    {
        return error == EAGAIN || error == EWOULDBLOCK || error == EBADF || error == EINVAL || error == EMSGSIZE
            || error == ENOBUFS || error == EIO || error == ENETDOWN || error == ENXIO;
    }

    [[nodiscard]] bool isIoUringUnsupported(int error)
    {
        return error == ENOSYS || error == EOPNOTSUPP || error == EBADF;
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
            m_wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        }

        ~TapNetworkBackend() override
        {
            {
                std::lock_guard lock(m_ringMutex);
                m_rings.clear();
            }
            shutdown();
            if (m_wakeFd >= 0)
                ::close(m_wakeFd);
        }

        [[nodiscard]] std::string_view name() const override { return m_name; }
        [[nodiscard]] std::uint16_t virtioNetHeaderSize() const override { return VnetHeaderSize; }

        [[nodiscard]] NetworkNativeHandle pollHandle() const override { return m_fd; }
        [[nodiscard]] bool supportsKernelOffload() const override { return true; }
        [[nodiscard]] bool supportsVirtioNetOffloads() const override { return true; }

        void waitReadable(int timeoutMilliseconds) override
        {
            if (m_shutdown.load(std::memory_order_acquire))
                return;

            std::array<pollfd, 2> descriptors {
                pollfd {
                    .fd = m_fd,
                    .events = POLLIN,
                    .revents = 0,
                },
                pollfd {
                    .fd = m_wakeFd,
                    .events = POLLIN,
                    .revents = 0,
                },
            };
            int result = 0;
            do {
                result = ::poll(descriptors.data(), m_wakeFd >= 0 ? 2 : 1, timeoutMilliseconds);
            } while (result < 0 && errno == EINTR);
        }

        void setQueueActive(bool active) override
        {
            if (m_fd < 0)
                return;
            // Best-effort: detaching a queue stops the kernel hashing flows to it.
            // Queue 0 is never detached, so a transient failure is non-fatal.
            ifreq request {};
            request.ifr_flags = static_cast<short>(active ? IFF_ATTACH_QUEUE : IFF_DETACH_QUEUE);
            static_cast<void>(::ioctl(m_fd, TUNSETQUEUE, &request));
        }

        void shutdown() override
        {
            m_shutdown.store(true, std::memory_order_release);
            m_useIoUring.store(false, std::memory_order_release);
            {
                std::lock_guard lock(m_ringMutex);
                for (const std::shared_ptr<IoUring>& ring : m_rings)
                    ring->cancel();
            }
            if (m_wakeFd >= 0) {
                const std::uint64_t one = 1;
                ssize_t result = 0;
                do {
                    result = ::write(m_wakeFd, &one, sizeof(one));
                } while (result < 0 && errno == EINTR);
            }
            if (m_fd >= 0) {
                ::close(m_fd);
                m_fd = -1;
            }
        }

        std::size_t read(std::span<std::uint8_t> packet) override
        {
            if (packet.empty() || m_shutdown.load(std::memory_order_acquire))
                return 0;
            std::array<iovec, 1> iov { iovec { packet.data(), packet.size() } };
            if (const std::optional<std::size_t> moved = readWithIoUring(iov))
                return *moved;

            ssize_t result = 0;
            do {
                result = ::read(m_fd, packet.data(), packet.size());
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (isReadTransient(errno))
                    return 0;
                throwErrno("read(TAP)");
            }
            return static_cast<std::size_t>(result);
        }

        bool write(std::span<const std::uint8_t> packet) override
        {
            if (packet.empty())
                return true;
            if (m_shutdown.load(std::memory_order_acquire))
                return false;
            std::array<iovec, 1> iov { iovec { const_cast<std::uint8_t*>(packet.data()), packet.size() } };
            if (const std::optional<bool> ok = writeWithIoUring(iov, packet.size()))
                return *ok;

            ssize_t result = 0;
            do {
                result = ::write(m_fd, packet.data(), packet.size());
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (isWriteDrop(errno))
                    return false;
                throwErrno("write(TAP)");
            }
            return static_cast<std::size_t>(result) == packet.size();
        }

        std::size_t readv(std::span<const NetSegment> segments) override
        {
            if (m_shutdown.load(std::memory_order_acquire))
                return 0;
            const int count = buildIovecs(segments);
            if (count == 0)
                return 0;
            if (const std::optional<std::size_t> moved = readWithIoUring({ iovecStorage(), static_cast<std::size_t>(count) }))
                return *moved;

            ssize_t result = 0;
            do {
                result = ::readv(m_fd, iovecStorage(), count);
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (isReadTransient(errno))
                    return 0;
                throwErrno("readv(TAP)");
            }
            return static_cast<std::size_t>(result);
        }

        bool writev(std::span<const NetSegment> segments) override
        {
            if (m_shutdown.load(std::memory_order_acquire))
                return false;
            std::size_t total = 0;
            for (const NetSegment& segment : segments) {
                if (segment.size > std::numeric_limits<std::size_t>::max() - total)
                    return false;
                total += segment.size;
            }
            const int count = buildIovecs(segments);
            if (count == 0)
                return total == 0;
            if (const std::optional<bool> ok = writeWithIoUring({ iovecStorage(), static_cast<std::size_t>(count) }, total))
                return *ok;

            ssize_t result = 0;
            do {
                result = ::writev(m_fd, iovecStorage(), count);
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (isWriteDrop(errno))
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

        [[nodiscard]] std::shared_ptr<IoUring> ringForThread()
        {
            static thread_local std::unordered_map<const TapNetworkBackend*, std::weak_ptr<IoUring>> rings;

            auto& weakRing = rings[this];
            if (auto ring = weakRing.lock())
                return ring;

            auto ring = std::make_shared<IoUring>(m_fd);
            {
                std::lock_guard lock(m_ringMutex);
                m_rings.push_back(ring);
            }
            weakRing = ring;
            return ring;
        }

        [[nodiscard]] std::optional<std::size_t> readWithIoUring(std::span<const iovec> buffers)
        {
            if (!m_useIoUring.load(std::memory_order_acquire))
                return std::nullopt;
            try {
                const int result = ringForThread()->readv(0, buffers);
                if (result >= 0)
                    return static_cast<std::size_t>(result);

                const int error = -result;
                if (isReadTransient(error))
                    return 0;
                if (isIoUringUnsupported(error)) {
                    m_useIoUring.store(false, std::memory_order_release);
                    return std::nullopt;
                }
                throwError(error, "io_uring readv(TAP)");
            } catch (const std::runtime_error&) {
                m_useIoUring.store(false, std::memory_order_release);
                return std::nullopt;
            }
        }

        [[nodiscard]] std::optional<bool> writeWithIoUring(std::span<const iovec> buffers, std::size_t total)
        {
            if (!m_useIoUring.load(std::memory_order_acquire))
                return std::nullopt;
            try {
                const int result = ringForThread()->writev(0, buffers);
                if (result >= 0)
                    return static_cast<std::size_t>(result) == total;

                const int error = -result;
                if (isWriteDrop(error))
                    return false;
                if (isIoUringUnsupported(error)) {
                    m_useIoUring.store(false, std::memory_order_release);
                    return std::nullopt;
                }
                throwError(error, "io_uring writev(TAP)");
            } catch (const std::runtime_error&) {
                m_useIoUring.store(false, std::memory_order_release);
                return std::nullopt;
            }
        }

        static constexpr std::size_t IovecCapacity = 1024; // <= IOV_MAX.

        std::string m_name;
        int m_fd { -1 };
        int m_wakeFd { -1 };
        std::atomic_bool m_shutdown { false };
        std::atomic_bool m_useIoUring { IoUring::available() };
        std::mutex m_ringMutex;
        std::vector<std::shared_ptr<IoUring>> m_rings;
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
