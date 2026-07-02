#include "platform/net/HostSocket.h"

#include <algorithm>
#include <array>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

namespace tinyvmm {

namespace {

    [[noreturn]] void throwWinsock(const char* what)
    {
        throw std::runtime_error(std::string(what) + " failed: WSA error " + std::to_string(::WSAGetLastError()));
    }

    [[nodiscard]] sockaddr_in makeSockaddr(std::uint32_t ip, std::uint16_t port)
    {
        sockaddr_in address {};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(ip);
        return address;
    }

    void setNonBlocking(SOCKET socket)
    {
        u_long enabled = 1;
        if (::ioctlsocket(socket, FIONBIO, &enabled) == SOCKET_ERROR)
            throwWinsock("ioctlsocket(FIONBIO)");
    }

    [[nodiscard]] SOCKET createSocket(int type, int protocol)
    {
        SOCKET socket = ::socket(AF_INET, type, protocol);
        if (socket == INVALID_SOCKET)
            throwWinsock("socket");
        try {
            setNonBlocking(socket);
        } catch (...) {
            ::closesocket(socket);
            throw;
        }
        return socket;
    }

    class WinsockRuntime {
    public:
        WinsockRuntime()
        {
            WSADATA data {};
            if (::WSAStartup(MAKEWORD(2, 2), &data) != 0)
                throwWinsock("WSAStartup");
        }

        ~WinsockRuntime()
        {
            ::WSACleanup();
        }

        WinsockRuntime(const WinsockRuntime&) = delete;
        WinsockRuntime& operator=(const WinsockRuntime&) = delete;
    };

    class WinsockHostSocket {
    public:
        explicit WinsockHostSocket(SOCKET socket)
            : m_socket(socket)
        {
        }

        virtual ~WinsockHostSocket()
        {
            if (m_socket != INVALID_SOCKET)
                ::closesocket(m_socket);
        }

        [[nodiscard]] SOCKET socket() const { return m_socket; }

    protected:
        SOCKET m_socket { INVALID_SOCKET };
    };

    class WinsockDatagramSocket final : public HostDatagramSocket, public WinsockHostSocket {
    public:
        explicit WinsockDatagramSocket(SOCKET socket)
            : WinsockHostSocket(socket)
        {
        }

        bool sendTo(std::span<const std::uint8_t> data, std::uint32_t ip, std::uint16_t port) override
        {
            const sockaddr_in address = makeSockaddr(ip, port);
            const int result = ::sendto(m_socket, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0,
                reinterpret_cast<const sockaddr*>(&address), sizeof(address));
            if (result == SOCKET_ERROR)
                return false;
            return result == static_cast<int>(data.size());
        }

        HostReceiveResult receiveFrom(std::span<std::uint8_t> buffer, std::uint32_t& sourceIp, std::uint16_t& sourcePort) override
        {
            sockaddr_in address {};
            int length = sizeof(address);
            const int result = ::recvfrom(m_socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0,
                reinterpret_cast<sockaddr*>(&address), &length);
            if (result == SOCKET_ERROR) {
                const int error = ::WSAGetLastError();
                if (error == WSAEWOULDBLOCK)
                    return { HostReceiveStatus::WouldBlock, 0 };
                return { HostReceiveStatus::Error, 0 };
            }
            sourceIp = ntohl(address.sin_addr.s_addr);
            sourcePort = ntohs(address.sin_port);
            return { HostReceiveStatus::Data, static_cast<std::size_t>(result) };
        }
    };

    class WinsockStreamSocket final : public HostStreamSocket, public WinsockHostSocket {
    public:
        explicit WinsockStreamSocket(SOCKET socket)
            : WinsockHostSocket(socket)
        {
        }

        bool startConnect(std::uint32_t ip, std::uint16_t port) override
        {
            const sockaddr_in address = makeSockaddr(ip, port);
            const int result = ::connect(m_socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
            if (result == 0) {
                m_state = HostConnectionState::Connected;
                return true;
            }
            const int error = ::WSAGetLastError();
            if (error == WSAEWOULDBLOCK || error == WSAEINPROGRESS) {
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

            WSAPOLLFD descriptor {
                .fd = m_socket,
                .events = POLLWRNORM,
                .revents = 0,
            };
            if (::WSAPoll(&descriptor, 1, 0) <= 0)
                return m_state;

            if ((descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                m_state = HostConnectionState::Failed;
            } else if ((descriptor.revents & POLLWRNORM) != 0) {
                int error = 0;
                int length = sizeof(error);
                if (::getsockopt(m_socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) == SOCKET_ERROR || error != 0)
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
            const int result = ::send(m_socket, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0);
            if (result == SOCKET_ERROR) {
                const int error = ::WSAGetLastError();
                if (error == WSAEWOULDBLOCK)
                    return 0;
                m_state = HostConnectionState::Failed;
                return 0;
            }
            return static_cast<std::size_t>(result);
        }

        HostReceiveResult receive(std::span<std::uint8_t> buffer) override
        {
            const int result = ::recv(m_socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0);
            if (result > 0)
                return { HostReceiveStatus::Data, static_cast<std::size_t>(result) };
            if (result == 0)
                return { HostReceiveStatus::Eof, 0 };

            const int error = ::WSAGetLastError();
            if (error == WSAEWOULDBLOCK)
                return { HostReceiveStatus::WouldBlock, 0 };
            m_state = HostConnectionState::Failed;
            return { HostReceiveStatus::Error, 0 };
        }

        void shutdownSend() override
        {
            ::shutdown(m_socket, SD_SEND);
        }

    private:
        HostConnectionState m_state { HostConnectionState::Closed };
    };

    [[nodiscard]] WinsockHostSocket* asWinsock(HostSocket* socket)
    {
        if (socket->type() == HostSocketType::Datagram)
            return static_cast<WinsockDatagramSocket*>(socket);
        return static_cast<WinsockStreamSocket*>(socket);
    }

    class WsaPollHostSocketReactor final : public HostSocketReactor {
    public:
        WsaPollHostSocketReactor()
        {
            createWakeSockets();
        }

        ~WsaPollHostSocketReactor() override
        {
            if (m_wakeSend != INVALID_SOCKET)
                ::closesocket(m_wakeSend);
            if (m_wakeReceive != INVALID_SOCKET)
                ::closesocket(m_wakeReceive);
        }

        std::unique_ptr<HostDatagramSocket> createDatagramSocket() override
        {
            return std::make_unique<WinsockDatagramSocket>(createSocket(SOCK_DGRAM, IPPROTO_UDP));
        }

        std::unique_ptr<HostStreamSocket> createStreamSocket() override
        {
            return std::make_unique<WinsockStreamSocket>(createSocket(SOCK_STREAM, IPPROTO_TCP));
        }

        void add(HostSocket* socket, bool wantRead, bool wantWrite) override
        {
            std::lock_guard lock(m_mutex);
            const auto existing = findEntry(socket);
            if (existing != m_entries.end()) {
                existing->wantRead = wantRead;
                existing->wantWrite = wantWrite;
            } else {
                m_entries.push_back({ socket, asWinsock(socket)->socket(), wantRead, wantWrite });
            }
            wake();
        }

        void update(HostSocket* socket, bool wantRead, bool wantWrite) override
        {
            std::lock_guard lock(m_mutex);
            const auto existing = findEntry(socket);
            if (existing != m_entries.end()) {
                existing->wantRead = wantRead;
                existing->wantWrite = wantWrite;
            }
            wake();
        }

        void remove(HostSocket* socket) override
        {
            std::lock_guard lock(m_mutex);
            const auto existing = findEntry(socket);
            if (existing != m_entries.end())
                m_entries.erase(existing);
            wake();
        }

        std::size_t wait(std::span<HostSocketReadiness> events, int timeoutMilliseconds) override
        {
            if (events.empty())
                return 0;

            std::vector<Entry> entries;
            {
                std::lock_guard lock(m_mutex);
                entries = m_entries;
            }

            std::vector<WSAPOLLFD> pollfds;
            pollfds.reserve(entries.size() + 1);
            pollfds.push_back({ .fd = m_wakeReceive, .events = POLLRDNORM, .revents = 0 });
            for (const Entry& entry : entries) {
                short interest = 0;
                if (entry.wantRead)
                    interest |= POLLRDNORM;
                if (entry.wantWrite)
                    interest |= POLLWRNORM;
                pollfds.push_back({ .fd = entry.socketHandle, .events = interest, .revents = 0 });
            }

            const int ready = ::WSAPoll(pollfds.data(), static_cast<ULONG>(pollfds.size()), timeoutMilliseconds);
            if (ready <= 0)
                return 0;

            std::size_t produced = 0;
            if ((pollfds[0].revents & POLLRDNORM) != 0)
                drainWake();

            for (std::size_t i = 0; i < entries.size() && produced < events.size(); ++i) {
                const short revents = pollfds[i + 1].revents;
                if (revents == 0)
                    continue;

                HostSocketReadiness& readiness = events[produced++];
                readiness.socket = entries[i].socket;
                readiness.readable = (revents & POLLRDNORM) != 0;
                readiness.writable = (revents & POLLWRNORM) != 0;
                readiness.error = (revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
            }
            return produced;
        }

        void wake() override
        {
            const char byte = 0;
            const int result = ::send(m_wakeSend, &byte, 1, 0);
            if (result == SOCKET_ERROR) {
                const int error = ::WSAGetLastError();
                if (error != WSAEWOULDBLOCK)
                    return;
            }
        }

    private:
        struct Entry {
            HostSocket* socket { nullptr };
            SOCKET socketHandle { INVALID_SOCKET };
            bool wantRead { false };
            bool wantWrite { false };
        };

        [[nodiscard]] std::vector<Entry>::iterator findEntry(HostSocket* socket)
        {
            return std::find_if(m_entries.begin(), m_entries.end(), [socket](const Entry& entry) {
                return entry.socket == socket;
            });
        }

        void createWakeSockets()
        {
            try {
                m_wakeReceive = createSocket(SOCK_DGRAM, IPPROTO_UDP);
                m_wakeSend = createSocket(SOCK_DGRAM, IPPROTO_UDP);

                sockaddr_in address = makeSockaddr(0x7f000001u, 0);
                if (::bind(m_wakeReceive, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR)
                    throwWinsock("bind(wake)");

                int length = sizeof(address);
                if (::getsockname(m_wakeReceive, reinterpret_cast<sockaddr*>(&address), &length) == SOCKET_ERROR)
                    throwWinsock("getsockname(wake)");
                if (::connect(m_wakeSend, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR)
                    throwWinsock("connect(wake)");
            } catch (...) {
                if (m_wakeSend != INVALID_SOCKET) {
                    ::closesocket(m_wakeSend);
                    m_wakeSend = INVALID_SOCKET;
                }
                if (m_wakeReceive != INVALID_SOCKET) {
                    ::closesocket(m_wakeReceive);
                    m_wakeReceive = INVALID_SOCKET;
                }
                throw;
            }
        }

        void drainWake()
        {
            std::array<char, 64> buffer {};
            while (::recv(m_wakeReceive, buffer.data(), static_cast<int>(buffer.size()), 0) > 0) { }
        }

        WinsockRuntime m_runtime;
        SOCKET m_wakeReceive { INVALID_SOCKET };
        SOCKET m_wakeSend { INVALID_SOCKET };
        std::mutex m_mutex;
        std::vector<Entry> m_entries;
    };

} // namespace

std::unique_ptr<HostSocketReactor> createHostSocketReactor()
{
    return std::make_unique<WsaPollHostSocketReactor>();
}

} // namespace tinyvmm
