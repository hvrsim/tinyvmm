#include "platform/net/HostSocket.h"

#include <cerrno>
#include <cstring>
#include <mutex>
#include <system_error>
#include <vector>

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace tinyvmm {

namespace {

    [[noreturn]] void throwErrno(const char* what)
    {
        throw std::system_error(errno, std::generic_category(), what);
    }

    [[nodiscard]] sockaddr_in makeSockaddr(std::uint32_t ip, std::uint16_t port)
    {
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(ip);
        return address;
    }

    // Common base so the reactor can reach the host fd of any socket it created.
    class PosixHostSocket {
    public:
        explicit PosixHostSocket(int fd)
            : m_fd(fd)
        {
        }

        virtual ~PosixHostSocket()
        {
            if (m_fd >= 0)
                ::close(m_fd);
        }

        [[nodiscard]] int fd() const { return m_fd; }

    protected:
        int m_fd { -1 };
    };

    class PosixDatagramSocket final : public HostDatagramSocket, public PosixHostSocket {
    public:
        explicit PosixDatagramSocket(int fd)
            : PosixHostSocket(fd)
        {
        }

        bool sendTo(std::span<const std::uint8_t> data, std::uint32_t ip, std::uint16_t port) override
        {
            const sockaddr_in address = makeSockaddr(ip, port);
            ssize_t result = 0;
            do {
                result = ::sendto(m_fd, data.data(), data.size(), MSG_NOSIGNAL,
                    reinterpret_cast<const sockaddr*>(&address), sizeof(address));
            } while (result < 0 && errno == EINTR);
            return result == static_cast<ssize_t>(data.size());
        }

        HostReceiveResult receiveFrom(std::span<std::uint8_t> buffer, std::uint32_t& sourceIp, std::uint16_t& sourcePort) override
        {
            sockaddr_in address {};
            socklen_t length = sizeof(address);
            ssize_t result = 0;
            do {
                result = ::recvfrom(m_fd, buffer.data(), buffer.size(), 0,
                    reinterpret_cast<sockaddr*>(&address), &length);
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    return { HostReceiveStatus::WouldBlock, 0 };
                return { HostReceiveStatus::Error, 0 };
            }
            sourceIp = ntohl(address.sin_addr.s_addr);
            sourcePort = ntohs(address.sin_port);
            return { HostReceiveStatus::Data, static_cast<std::size_t>(result) };
        }
    };

    class PosixStreamSocket final : public HostStreamSocket, public PosixHostSocket {
    public:
        explicit PosixStreamSocket(int fd)
            : PosixHostSocket(fd)
        {
        }

        bool startConnect(std::uint32_t ip, std::uint16_t port) override
        {
            const sockaddr_in address = makeSockaddr(ip, port);
            int result = 0;
            do {
                result = ::connect(m_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
            } while (result < 0 && errno == EINTR);

            if (result == 0) {
                m_state = HostConnectionState::Connected;
                return true;
            }
            if (errno == EINPROGRESS) {
                m_state = HostConnectionState::Connecting;
                return true;
            }
            m_state = HostConnectionState::Failed;
            return false;
        }

        HostConnectionState state() override
        {
            if (m_state != HostConnectionState::Connecting)
                return m_state;

            // Writable (with SO_ERROR clear) means the non-blocking connect
            // completed; an error/hangup means it was refused.
            pollfd descriptor { .fd = m_fd, .events = POLLOUT, .revents = 0 };
            if (::poll(&descriptor, 1, 0) <= 0)
                return m_state;

            if ((descriptor.revents & (POLLERR | POLLHUP)) != 0) {
                m_state = HostConnectionState::Failed;
            } else if ((descriptor.revents & POLLOUT) != 0) {
                int error = 0;
                socklen_t length = sizeof(error);
                if (::getsockopt(m_fd, SOL_SOCKET, SO_ERROR, &error, &length) < 0 || error != 0)
                    m_state = HostConnectionState::Failed;
                else
                    m_state = HostConnectionState::Connected;
            }
            return m_state;
        }

        std::size_t send(std::span<const std::uint8_t> data) override
        {
            if (data.empty())
                return 0;
            ssize_t result = 0;
            do {
                result = ::send(m_fd, data.data(), data.size(), MSG_NOSIGNAL);
            } while (result < 0 && errno == EINTR);

            if (result < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    return 0; // Write-blocked; caller re-arms writable interest.
                m_state = HostConnectionState::Failed;
                return 0;
            }
            return static_cast<std::size_t>(result);
        }

        HostReceiveResult receive(std::span<std::uint8_t> buffer) override
        {
            ssize_t result = 0;
            do {
                result = ::recv(m_fd, buffer.data(), buffer.size(), 0);
            } while (result < 0 && errno == EINTR);

            if (result > 0)
                return { HostReceiveStatus::Data, static_cast<std::size_t>(result) };
            if (result == 0) {
                return { HostReceiveStatus::Eof, 0 };
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return { HostReceiveStatus::WouldBlock, 0 };
            m_state = HostConnectionState::Failed;
            return { HostReceiveStatus::Error, 0 };
        }

        void shutdownSend() override
        {
            ::shutdown(m_fd, SHUT_WR);
        }

    private:
        HostConnectionState m_state { HostConnectionState::Closed };
    };

    [[nodiscard]] int createHostFd(int type)
    {
        const int fd = ::socket(AF_INET, type | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0)
            throwErrno("socket");
        return fd;
    }

    [[nodiscard]] PosixHostSocket* asPosix(HostSocket* socket)
    {
        // Every socket the reactor multiplexes was minted by createDatagramSocket
        // or createStreamSocket, so this cross-cast is always valid.
        if (socket->type() == HostSocketType::Datagram)
            return static_cast<PosixDatagramSocket*>(socket);
        return static_cast<PosixStreamSocket*>(socket);
    }

    class EpollHostSocketReactor final : public HostSocketReactor {
    public:
        EpollHostSocketReactor()
        {
            m_epollFd = ::epoll_create1(EPOLL_CLOEXEC);
            if (m_epollFd < 0)
                throwErrno("epoll_create1");
            m_wakeFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            if (m_wakeFd < 0) {
                const int savedErrno = errno;
                ::close(m_epollFd);
                throw std::system_error(savedErrno, std::generic_category(), "eventfd");
            }
            epoll_event event {};
            event.events = EPOLLIN;
            event.data.ptr = nullptr; // Sentinel identifying the wake fd.
            if (::epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_wakeFd, &event) < 0) {
                const int savedErrno = errno;
                ::close(m_wakeFd);
                ::close(m_epollFd);
                throw std::system_error(savedErrno, std::generic_category(), "epoll_ctl(wake)");
            }
        }

        ~EpollHostSocketReactor() override
        {
            if (m_wakeFd >= 0)
                ::close(m_wakeFd);
            if (m_epollFd >= 0)
                ::close(m_epollFd);
        }

        std::unique_ptr<HostDatagramSocket> createDatagramSocket() override
        {
            return std::make_unique<PosixDatagramSocket>(createHostFd(SOCK_DGRAM));
        }

        std::unique_ptr<HostStreamSocket> createStreamSocket() override
        {
            return std::make_unique<PosixStreamSocket>(createHostFd(SOCK_STREAM));
        }

        void add(HostSocket* socket, bool wantRead, bool wantWrite) override
        {
            control(EPOLL_CTL_ADD, socket, wantRead, wantWrite);
        }

        void update(HostSocket* socket, bool wantRead, bool wantWrite) override
        {
            control(EPOLL_CTL_MOD, socket, wantRead, wantWrite);
        }

        void remove(HostSocket* socket) override
        {
            ::epoll_ctl(m_epollFd, EPOLL_CTL_DEL, asPosix(socket)->fd(), nullptr);
        }

        std::size_t wait(std::span<HostSocketReadiness> events, int timeoutMilliseconds) override
        {
            if (events.empty())
                return 0;
            if (m_scratch.size() < events.size())
                m_scratch.resize(events.size());

            int count = 0;
            do {
                count = ::epoll_wait(m_epollFd, m_scratch.data(), static_cast<int>(events.size()), timeoutMilliseconds);
            } while (count < 0 && errno == EINTR);
            if (count <= 0)
                return 0;

            std::size_t produced = 0;
            for (int i = 0; i < count; ++i) {
                const epoll_event& raw = m_scratch[static_cast<std::size_t>(i)];
                if (raw.data.ptr == nullptr) {
                    drainWake();
                    continue;
                }
                HostSocketReadiness& readiness = events[produced++];
                readiness.socket = static_cast<HostSocket*>(raw.data.ptr);
                readiness.readable = (raw.events & (EPOLLIN | EPOLLRDHUP)) != 0;
                readiness.writable = (raw.events & EPOLLOUT) != 0;
                readiness.error = (raw.events & (EPOLLERR | EPOLLHUP)) != 0;
            }
            return produced;
        }

        void wake() override
        {
            const std::uint64_t one = 1;
            ssize_t result = 0;
            do {
                result = ::write(m_wakeFd, &one, sizeof(one));
            } while (result < 0 && errno == EINTR);
        }

    private:
        void control(int operation, HostSocket* socket, bool wantRead, bool wantWrite)
        {
            std::uint32_t interest = static_cast<std::uint32_t>(EPOLLRDHUP);
            if (wantRead)
                interest |= static_cast<std::uint32_t>(EPOLLIN);
            if (wantWrite)
                interest |= static_cast<std::uint32_t>(EPOLLOUT);
            epoll_event event {};
            event.events = interest;
            event.data.ptr = socket;
            ::epoll_ctl(m_epollFd, operation, asPosix(socket)->fd(), &event);
        }

        void drainWake()
        {
            std::uint64_t value = 0;
            ssize_t result = 0;
            do {
                result = ::read(m_wakeFd, &value, sizeof(value));
            } while (result < 0 && errno == EINTR);
        }

        int m_epollFd { -1 };
        int m_wakeFd { -1 };
        std::vector<epoll_event> m_scratch;
    };

} // namespace

std::unique_ptr<HostSocketReactor> createHostSocketReactor()
{
    return std::make_unique<EpollHostSocketReactor>();
}

} // namespace tinyvmm
