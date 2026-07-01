#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

// The host-transport seam for the userspace network engine. The engine in
// core/net/ reverse-engineers guest frames into flows and drives them entirely
// through these interfaces, so it never touches an OS socket API directly. The
// POSIX implementation (HostSocket.cpp) backs them with BSD sockets + epoll
// today; a Windows port supplies a Winsock/IOCP implementation of the same
// interfaces without the engine changing. All addresses are host byte order.

namespace tinyvmm {

enum class HostSocketType {
    Datagram, // Connectionless (UDP): sendTo/receiveFrom to arbitrary peers.
    Stream, // Connection-oriented (TCP): startConnect then send/receive.
};

// Outcome of a non-blocking receive on a host socket.
enum class HostReceiveStatus {
    Data, // Bytes were read into the buffer.
    WouldBlock, // Nothing ready; try again after the reactor reports readable.
    Eof, // Stream peer closed its send side (orderly shutdown).
    Error, // The connection was reset or failed.
};

struct HostReceiveResult {
    HostReceiveStatus status { HostReceiveStatus::WouldBlock };
    std::size_t size { 0 };
};

enum class HostConnectionState {
    Connecting, // Non-blocking connect still in progress.
    Connected, // Ready for send/receive.
    Failed, // Connect failed or the peer reset the connection.
    Closed, // Fully torn down.
};

// Base for anything the reactor multiplexes. Concrete sockets are created by the
// reactor so it can wrap them around the right host handle.
class HostSocket {
public:
    virtual ~HostSocket() = default;

    HostSocket(const HostSocket&) = delete;
    HostSocket& operator=(const HostSocket&) = delete;

    [[nodiscard]] virtual HostSocketType type() const = 0;

protected:
    HostSocket() = default;
};

// Connectionless host socket used for UDP NAT flows.
class HostDatagramSocket : public HostSocket {
public:
    [[nodiscard]] HostSocketType type() const final { return HostSocketType::Datagram; }

    // Send one datagram to (ip, port). Returns false if the datagram was dropped
    // (e.g. the send buffer is momentarily full); the engine treats UDP as lossy.
    [[nodiscard]] virtual bool sendTo(std::span<const std::uint8_t> data, std::uint32_t ip, std::uint16_t port) = 0;

    // Receive one datagram, reporting the peer that sent it. WouldBlock means the
    // socket is drained.
    [[nodiscard]] virtual HostReceiveResult receiveFrom(std::span<std::uint8_t> buffer, std::uint32_t& sourceIp, std::uint16_t& sourcePort) = 0;
};

// Connection-oriented host socket used for TCP NAT flows.
class HostStreamSocket : public HostSocket {
public:
    [[nodiscard]] HostSocketType type() const final { return HostSocketType::Stream; }

    // Begin a non-blocking connect. Poll state() (typically after a writable
    // event) until it leaves Connecting.
    [[nodiscard]] virtual bool startConnect(std::uint32_t ip, std::uint16_t port) = 0;
    [[nodiscard]] virtual HostConnectionState state() = 0;

    // Queue as much of data as the send buffer accepts; returns the count taken
    // (0 means the socket is write-blocked, so ask the reactor for writable).
    [[nodiscard]] virtual std::size_t send(std::span<const std::uint8_t> data) = 0;
    [[nodiscard]] virtual HostReceiveResult receive(std::span<std::uint8_t> buffer) = 0;

    // Half-close: send a FIN once buffered data has drained.
    virtual void shutdownSend() = 0;
};

// One socket's readiness as reported by HostSocketReactor::wait().
struct HostSocketReadiness {
    HostSocket* socket { nullptr };
    bool readable { false };
    bool writable { false };
    bool error { false };
};

// Multiplexes many host sockets on one thread. epoll on Linux; a Windows port
// would back this with WSAPoll/IOCP. Interest changes and wake() are safe to call
// from other threads (e.g. a vCPU thread submitting a new guest flow), which is
// why the engine can register a freshly created socket while the reactor thread
// is blocked in wait().
class HostSocketReactor {
public:
    virtual ~HostSocketReactor() = default;

    HostSocketReactor(const HostSocketReactor&) = delete;
    HostSocketReactor& operator=(const HostSocketReactor&) = delete;

    [[nodiscard]] virtual std::unique_ptr<HostDatagramSocket> createDatagramSocket() = 0;
    [[nodiscard]] virtual std::unique_ptr<HostStreamSocket> createStreamSocket() = 0;

    virtual void add(HostSocket* socket, bool wantRead, bool wantWrite) = 0;
    virtual void update(HostSocket* socket, bool wantRead, bool wantWrite) = 0;
    virtual void remove(HostSocket* socket) = 0;

    // Block up to timeoutMilliseconds for readiness (or a wake()); fills events
    // and returns how many were reported. A negative timeout blocks indefinitely.
    [[nodiscard]] virtual std::size_t wait(std::span<HostSocketReadiness> events, int timeoutMilliseconds) = 0;

    // Interrupt an in-flight wait() from another thread so it observes interest
    // changes made since it began blocking.
    virtual void wake() = 0;

protected:
    HostSocketReactor() = default;
};

// Creates the host's socket reactor. This is the network-transport seam a Windows
// port implements alongside the POSIX one (guarded in platform/CMakeLists.txt).
[[nodiscard]] std::unique_ptr<HostSocketReactor> createHostSocketReactor();

} // namespace tinyvmm
