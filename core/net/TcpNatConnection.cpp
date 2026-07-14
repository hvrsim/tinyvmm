#include "core/net/TcpNatConnection.h"

#include "core/net/FrameBuilder.h"

#include <algorithm>

namespace tinyvmm {

namespace {

    // Largest TCP payload we place in one guest-bound segment. Kept under a
    // 1500-byte MTU so a frame never needs guest-side reassembly.
    constexpr std::size_t SegmentPayloadMax = 1400;

    // Cap on buffered guest->host bytes; also the receive window we advertise to
    // the guest, so it never sends more than we can hold while the host drains.
    constexpr std::size_t HostSendBufferCap = 256 * 1024;

    // Serial-number comparison (RFC 1982): true when a is at or before b.
    [[nodiscard]] bool sequenceLessEqual(std::uint32_t a, std::uint32_t b)
    {
        return static_cast<std::int32_t>(a - b) <= 0;
    }

} // namespace

TcpNatConnection::TcpNatConnection(HostSocketReactor& reactor, GuestFrameSink& sink, const LinkEndpoints& link,
    const FlowKey& key, std::unique_ptr<HostStreamSocket> socket, const TcpHeader& syn, std::uint32_t initialSequence)
    : m_reactor(reactor)
    , m_sink(sink)
    , m_link(link)
    , m_key(key)
    , m_socket(std::move(socket))
    , m_sendNext(initialSequence)
    , m_sendUnacked(initialSequence)
    , m_receiveNext(syn.sequence + 1) // The SYN consumes one sequence number.
    , m_guestWindow(syn.window)
{
    // Watch for the non-blocking connect to complete (writable), then we send the
    // SYN-ACK. If it fails synchronously, refuse the connection immediately.
    m_reactor.add(m_socket.get(), false, true);
    if (!m_socket->startConnect(m_key.remoteIp.value, m_key.remotePort)) {
        sendReset();
        m_state = State::Reset;
    }
}

TcpNatConnection::~TcpNatConnection()
{
    m_reactor.remove(m_socket.get());
}

void TcpNatConnection::onGuestSegment(const TcpHeader& header, std::span<const std::uint8_t> payload)
{
    touch();
    m_guestWindow = header.window;

    if (header.hasFlag(TcpFlag::Rst)) {
        m_state = State::Reset;
        return;
    }

    if (header.hasFlag(TcpFlag::Ack))
        handleAck(header.acknowledgement);

    if (m_state != State::Established) {
        // While connecting we have not sent a SYN-ACK yet, so any data is
        // premature; a retransmitted SYN needs no action.
        return;
    }

    const bool inOrder = header.sequence == m_receiveNext;
    bool consumedSequence = false;

    if (inOrder && !m_guestFinReceived) {
        if (!payload.empty()) {
            acceptGuestData(payload);
            m_receiveNext += static_cast<std::uint32_t>(payload.size());
            consumedSequence = true;
            if (m_state == State::Reset)
                return;
        }
        if (header.hasFlag(TcpFlag::Fin)) {
            m_guestFinReceived = true;
            m_receiveNext += 1; // The FIN consumes one sequence number.
            consumedSequence = true;
            if (pendingToHost().empty())
                m_socket->shutdownSend();
            else
                m_shutdownPending = true;
        }
    } else if (!payload.empty() || header.hasFlag(TcpFlag::Fin)) {
        // Out-of-order (or post-FIN) data on a lossless link: re-acknowledge so
        // the guest resynchronises, but do not consume it.
        consumedSequence = true;
    }

    if (consumedSequence)
        sendAck();

    // A guest ACK may have opened our send window; pull more from the host.
    pumpHostToGuest();
    checkClose();
    updateInterest();
}

void TcpNatConnection::onHostEvent(bool readable, bool writable, bool error)
{
    touch();

    if (m_state == State::Connecting) {
        const HostConnectionState state = m_socket->state();
        if (state == HostConnectionState::Connected)
            completeHandshake();
        else if (state == HostConnectionState::Failed || error) {
            sendReset();
            m_state = State::Reset;
        }
        updateInterest();
        return;
    }

    if (m_state != State::Established)
        return;

    if (writable)
        drainToHost();
    if ((readable || error) && m_state == State::Established)
        pumpHostToGuest();

    checkClose();
    updateInterest();
}

void TcpNatConnection::completeHandshake()
{
    sendSynAck();
    m_state = State::Established;
    pumpHostToGuest();
}

void TcpNatConnection::handleAck(std::uint32_t acknowledgement)
{
    const std::uint32_t inflight = inflightToGuest();
    const std::uint32_t acked = acknowledgement - m_sendUnacked;
    if (acked != 0 && acked <= inflight) {
        m_sendUnacked = acknowledgement;
        if (m_finToGuestSent && sequenceLessEqual(m_finSequence + 1, m_sendUnacked))
            m_finToGuestAcked = true;
    }
}

void TcpNatConnection::acceptGuestData(std::span<const std::uint8_t> payload)
{
    // Fast path: with nothing buffered, stream straight from the guest frame to
    // the host socket (no copy); only the unsent remainder is stashed. Anything
    // already buffered forces ordering, so append behind it and drain.
    if (pendingToHost().empty()) {
        const std::size_t sent = m_socket->send(payload);
        if (sent == 0 && m_socket->state() == HostConnectionState::Failed) {
            sendReset();
            m_state = State::Reset;
            return;
        }
        if (sent < payload.size())
            appendToHost(payload.subspan(sent));
    } else {
        appendToHost(payload);
        drainToHost();
    }
}

void TcpNatConnection::appendToHost(std::span<const std::uint8_t> payload)
{
    const std::size_t buffered = pendingToHost().size();
    const std::size_t room = HostSendBufferCap > buffered ? HostSendBufferCap - buffered : 0;
    const std::size_t take = std::min(room, payload.size());
    if (take == 0)
        return;

    // Keep a consumed prefix so partial drains do not memmove the remaining
    // bytes on every append. Compact only after at least half the storage is
    // dead, which amortizes the copy while bounding retained storage.
    if (m_toHostConsumed >= buffered && m_toHostConsumed > 0) {
        m_toHost.erase(m_toHost.begin(), m_toHost.begin() + static_cast<std::ptrdiff_t>(m_toHostConsumed));
        m_toHostConsumed = 0;
    }
    m_toHost.insert(m_toHost.end(), payload.begin(), payload.begin() + static_cast<std::ptrdiff_t>(take));
}

void TcpNatConnection::drainToHost()
{
    while (true) {
        const std::span<const std::uint8_t> pending = pendingToHost();
        if (pending.empty())
            break;
        const std::size_t sent = m_socket->send(pending);
        if (sent == 0) {
            if (m_socket->state() == HostConnectionState::Failed) {
                sendReset();
                m_state = State::Reset;
            }
            break; // Write-blocked: keep the buffered data and wait for writable.
        }
        m_toHostConsumed += sent;
    }

    if (pendingToHost().empty()) {
        m_toHost.clear();
        m_toHostConsumed = 0;
        if (m_shutdownPending) {
            m_socket->shutdownSend();
            m_shutdownPending = false;
        }
    }
}

void TcpNatConnection::pumpHostToGuest()
{
    if (m_state != State::Established || m_hostEof)
        return;

    while (true) {
        const std::uint32_t inflight = inflightToGuest();
        const std::uint32_t available = m_guestWindow > inflight ? m_guestWindow - inflight : 0;
        if (available == 0)
            break; // Guest receive window is full; wait for an ACK to open it.

        const std::span<std::uint8_t> frame = m_sink.reserveFrame();
        if (frame.empty())
            break; // Receive backlog full; retry on the next wakeup.

        const std::size_t room = std::min<std::size_t>({ available, SegmentPayloadMax, frame.size() - TcpPayloadOffset });
        // Receive host bytes straight into the guest-bound frame (zero copy), then
        // stamp the TCP/IP/Ethernet headers around them.
        const HostReceiveResult result = m_socket->receive(frame.subspan(TcpPayloadOffset, room));
        if (result.status == HostReceiveStatus::Data) {
            const std::size_t length = writeTcpSegment(frame, m_link, m_key.remoteIp, m_key.remotePort,
                m_key.guestIp, m_key.guestPort, m_sendNext, m_receiveNext, TcpFlag::Psh | TcpFlag::Ack,
                localWindow(), result.size, m_ipIdentification++);
            m_sink.commitFrame(length);
            m_sendNext += static_cast<std::uint32_t>(result.size);
            continue;
        }

        m_sink.commitFrame(0); // Release the unused reservation.
        if (result.status == HostReceiveStatus::Eof) {
            m_hostEof = true;
            sendFinToGuest();
        } else if (result.status == HostReceiveStatus::Error) {
            sendReset();
            m_state = State::Reset;
        }
        break; // Eof, Error, or WouldBlock.
    }
}

void TcpNatConnection::sendControl(std::uint8_t flags, std::uint16_t window)
{
    const std::span<std::uint8_t> frame = m_sink.reserveFrame();
    if (frame.empty())
        return; // Receive backlog full; the guest recovers via retransmission.
    const std::size_t length = writeTcpSegment(frame, m_link, m_key.remoteIp, m_key.remotePort, m_key.guestIp,
        m_key.guestPort, m_sendNext, m_receiveNext, flags, window, 0, m_ipIdentification++);
    m_sink.commitFrame(length);
}

void TcpNatConnection::sendSynAck()
{
    sendControl(TcpFlag::Syn | TcpFlag::Ack, localWindow());
    m_sendNext += 1; // The SYN-ACK consumes one sequence number.
}

void TcpNatConnection::sendAck()
{
    sendControl(TcpFlag::Ack, localWindow());
}

void TcpNatConnection::sendFinToGuest()
{
    m_finSequence = m_sendNext;
    m_finToGuestSent = true;
    sendControl(TcpFlag::Fin | TcpFlag::Ack, localWindow());
    m_sendNext += 1; // The FIN consumes one sequence number.
}

void TcpNatConnection::sendReset()
{
    sendControl(TcpFlag::Rst | TcpFlag::Ack, 0);
}

void TcpNatConnection::checkClose()
{
    if (m_state != State::Established)
        return;
    if (m_guestFinReceived && m_hostEof && m_finToGuestAcked && pendingToHost().empty())
        m_state = State::Closed;
}

void TcpNatConnection::updateInterest()
{
    if (finished())
        return;
    const bool wantWrite = m_state == State::Connecting || !pendingToHost().empty();
    const bool windowOpen = m_guestWindow > inflightToGuest();
    const bool wantRead = m_state == State::Established && !m_hostEof && windowOpen;
    m_reactor.update(m_socket.get(), wantRead, wantWrite);
}

std::span<const std::uint8_t> TcpNatConnection::pendingToHost() const
{
    return std::span<const std::uint8_t>(m_toHost).subspan(m_toHostConsumed);
}

std::uint16_t TcpNatConnection::localWindow() const
{
    const std::size_t buffered = pendingToHost().size();
    const std::size_t room = HostSendBufferCap > buffered ? HostSendBufferCap - buffered : 0;
    return static_cast<std::uint16_t>(std::min<std::size_t>(room, 0xffff));
}

} // namespace tinyvmm
