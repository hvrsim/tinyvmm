#include "core/NetworkBackend.h"

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

#if defined(__linux__)
#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace tinyvmm {

namespace {

#if defined(__linux__)

    [[noreturn]] void throwErrno(const char* what)
    {
        throw std::system_error(errno, std::generic_category(), what);
    }

    class TapNetworkBackend final : public NetworkBackend {
    public:
        static constexpr std::uint16_t VnetHeaderSize = 12;

        explicit TapNetworkBackend(std::string_view interfaceName)
            : m_name(interfaceName)
        {
            m_fd = ::open("/dev/net/tun", O_RDWR | O_NONBLOCK | O_CLOEXEC);
            if (m_fd < 0)
                throwErrno("open(/dev/net/tun)");

            ifreq request {};
            request.ifr_flags = IFF_TAP | IFF_NO_PI | IFF_VNET_HDR;
            if (!m_name.empty()) {
                if (m_name.size() >= IFNAMSIZ) {
                    ::close(m_fd);
                    m_fd = -1;
                    throw std::runtime_error("TAP interface name is too long: " + m_name);
                }
                std::memcpy(request.ifr_name, m_name.data(), m_name.size());
            }

            if (::ioctl(m_fd, TUNSETIFF, &request) < 0) {
                const int savedErrno = errno;
                ::close(m_fd);
                m_fd = -1;
                throw std::system_error(savedErrno, std::generic_category(), "TUNSETIFF");
            }

            int vnetHeaderSize = VnetHeaderSize;
            if (::ioctl(m_fd, TUNSETVNETHDRSZ, &vnetHeaderSize) < 0) {
                const int savedErrno = errno;
                ::close(m_fd);
                m_fd = -1;
                throw std::system_error(savedErrno, std::generic_category(), "TUNSETVNETHDRSZ");
            }

            const unsigned int offloads = TUN_F_CSUM | TUN_F_TSO4 | TUN_F_TSO6 | TUN_F_TSO_ECN;
            if (::ioctl(m_fd, TUNSETOFFLOAD, offloads) < 0) {
                const int savedErrno = errno;
                ::close(m_fd);
                m_fd = -1;
                throw std::system_error(savedErrno, std::generic_category(), "TUNSETOFFLOAD");
            }

            m_name = request.ifr_name;
        }

        ~TapNetworkBackend() override
        {
            if (m_fd >= 0)
                ::close(m_fd);
        }

        TapNetworkBackend(TapNetworkBackend&& other) noexcept
            : m_name(std::move(other.m_name))
            , m_fd(std::exchange(other.m_fd, -1))
        {
        }

        TapNetworkBackend& operator=(TapNetworkBackend&& other) noexcept
        {
            if (this != &other) {
                if (m_fd >= 0)
                    ::close(m_fd);
                m_name = std::move(other.m_name);
                m_fd = std::exchange(other.m_fd, -1);
            }
            return *this;
        }

        [[nodiscard]] std::string_view name() const override { return m_name; }
        [[nodiscard]] int descriptor() const override { return m_fd; }
        [[nodiscard]] std::uint16_t virtioNetHeaderSize() const override { return VnetHeaderSize; }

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

    private:
        std::string m_name;
        int m_fd { -1 };
    };

#endif

} // namespace

std::unique_ptr<NetworkBackend> createTapNetworkBackend(std::string_view interfaceName)
{
#if defined(__linux__)
    return std::make_unique<TapNetworkBackend>(interfaceName);
#else
    static_cast<void>(interfaceName);
    throw std::runtime_error("TAP networking is only supported on Linux");
#endif
}

} // namespace tinyvmm
