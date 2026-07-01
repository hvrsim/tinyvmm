#pragma once

#include "core/net/NetworkFlow.h"
#include "core/net/NetworkProtocols.h"
#include "platform/net/HostSocket.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace tinyvmm {

// One guest TCP flow bridged to a host stream socket. The engine terminates the
// guest's connection locally (acting as the remote peer) and proxies its byte
// stream to a real host socket, so the guest gets full TCP semantics while the
// VMM only ever speaks portable stream sockets. The guest link is lossless
// (frames are copied into guest RAM), so there is no retransmission: correctness
// comes from honouring the peer receive windows in both directions and from the
// host socket's own reliability.
//
// A connection is created, driven, and destroyed entirely on the engine's single
// reactor thread, so it needs no internal locking. It registers its host socket
// with the reactor on construction and deregisters on destruction.
class TcpNatConnection {
public:
    TcpNatConnection(HostSocketReactor& reactor, GuestFrameSink& sink, const LinkEndpoints& link,
        const FlowKey& key, std::unique_ptr<HostStreamSocket> socket, const TcpHeader& syn, std::uint32_t initialSequence);
    ~TcpNatConnection();

    TcpNatConnection(const TcpNatConnection&) = delete;
    TcpNatConnection& operator=(const TcpNatConnection&) = delete;

    // Feed a guest->us segment (already parsed) with its TCP payload.
    void onGuestSegment(const TcpHeader& header, std::span<const std::uint8_t> payload);
    // Handle a reactor readiness notification for this flow's host socket.
    void onHostEvent(bool readable, bool writable, bool error);

    [[nodiscard]] const FlowKey& key() const { return m_key; }
    [[nodiscard]] HostStreamSocket* socket() const { return m_socket.get(); }
    [[nodiscard]] bool finished() const { return m_state == State::Closed || m_state == State::Reset; }
    [[nodiscard]] std::chrono::steady_clock::time_point lastActivity() const { return m_lastActivity; }

private:
    enum class State {
        Connecting, // Guest SYN seen; host connect in flight.
        Established, // Handshake complete; relaying.
        Closed, // Both directions closed and acknowledged.
        Reset, // Aborted (RST in either direction).
    };

    void completeHandshake();
    void handleAck(std::uint32_t acknowledgement);
    void acceptGuestData(std::span<const std::uint8_t> payload);
    void appendToHost(std::span<const std::uint8_t> payload);
    void drainToHost();
    void pumpHostToGuest();

    void sendControl(std::uint8_t flags, std::uint16_t window);
    void sendSynAck();
    void sendAck();
    void sendFinToGuest();
    void sendReset();
    void checkClose();
    void updateInterest();

    [[nodiscard]] std::span<const std::uint8_t> pendingToHost() const;
    [[nodiscard]] std::uint32_t inflightToGuest() const { return m_sendNext - m_sendUnacked; }
    [[nodiscard]] std::uint16_t localWindow() const;
    void touch() { m_lastActivity = std::chrono::steady_clock::now(); }

    HostSocketReactor& m_reactor;
    GuestFrameSink& m_sink;
    LinkEndpoints m_link;
    FlowKey m_key;
    std::unique_ptr<HostStreamSocket> m_socket;

    State m_state { State::Connecting };

    std::uint32_t m_sendNext { 0 }; // Next seq we assign to a byte sent to the guest.
    std::uint32_t m_sendUnacked { 0 }; // Oldest unacknowledged seq we sent to the guest.
    std::uint32_t m_receiveNext { 0 }; // Next seq we expect from the guest.
    std::uint32_t m_guestWindow { 0 }; // Guest's advertised receive window (bytes).
    std::uint32_t m_finSequence { 0 }; // Seq number of the FIN we sent the guest.

    bool m_guestFinReceived { false };
    bool m_hostEof { false };
    bool m_finToGuestSent { false };
    bool m_finToGuestAcked { false };
    bool m_shutdownPending { false }; // Guest FIN seen but host send buffer not yet drained.

    std::vector<std::uint8_t> m_toHost; // Guest->host bytes awaiting the host socket.
    std::size_t m_toHostConsumed { 0 }; // Prefix of m_toHost already sent.
    std::uint16_t m_ipIdentification { 0 };

    std::chrono::steady_clock::time_point m_lastActivity { std::chrono::steady_clock::now() };
};

} // namespace tinyvmm
