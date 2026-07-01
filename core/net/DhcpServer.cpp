#include "core/net/DhcpServer.h"

#include <array>

namespace tinyvmm {

namespace {

    constexpr std::size_t BootpFixedSize = 236; // Up to (but excluding) the magic cookie.
    constexpr std::uint32_t MagicCookie = 0x63825363;

    constexpr std::uint8_t OptionSubnetMask = 1;
    constexpr std::uint8_t OptionRouter = 3;
    constexpr std::uint8_t OptionDnsServer = 6;
    constexpr std::uint8_t OptionLeaseTime = 51;
    constexpr std::uint8_t OptionMessageType = 53;
    constexpr std::uint8_t OptionServerId = 54;
    constexpr std::uint8_t OptionEnd = 255;
    constexpr std::uint8_t OptionPad = 0;

    constexpr std::uint8_t DhcpDiscover = 1;
    constexpr std::uint8_t DhcpOffer = 2;
    constexpr std::uint8_t DhcpRequest = 3;
    constexpr std::uint8_t DhcpAck = 5;

    // Finds a DHCP option's first payload byte, walking the TLV list past the
    // magic cookie. Returns 0 (an invalid message type) when absent.
    [[nodiscard]] std::uint8_t findMessageType(std::span<const std::uint8_t> request)
    {
        std::size_t index = BootpFixedSize + 4; // Skip fixed area + magic cookie.
        while (index < request.size()) {
            const std::uint8_t code = request[index++];
            if (code == OptionEnd)
                break;
            if (code == OptionPad)
                continue;
            if (index >= request.size())
                break;
            const std::uint8_t length = request[index++];
            if (index + length > request.size())
                break;
            if (code == OptionMessageType && length >= 1)
                return request[index];
            index += length;
        }
        return 0;
    }

    void appendOption(std::vector<std::uint8_t>& reply, std::uint8_t code, std::span<const std::uint8_t> value)
    {
        reply.push_back(code);
        reply.push_back(static_cast<std::uint8_t>(value.size()));
        reply.insert(reply.end(), value.begin(), value.end());
    }

    void appendIpOption(std::vector<std::uint8_t>& reply, std::uint8_t code, Ipv4Address address)
    {
        std::array<std::uint8_t, 4> bytes {};
        address.toBe(bytes, 0);
        appendOption(reply, code, bytes);
    }

} // namespace

std::optional<std::vector<std::uint8_t>> DhcpServer::handle(std::span<const std::uint8_t> request) const
{
    if (request.size() < BootpFixedSize + 4)
        return std::nullopt;
    if (request[0] != 1 || request[1] != 1 || request[2] != 6) // BOOTREQUEST, Ethernet, 6-byte MAC.
        return std::nullopt;
    if (loadBe32(request, BootpFixedSize) != MagicCookie)
        return std::nullopt;

    std::uint8_t responseType = 0;
    switch (findMessageType(request)) {
    case DhcpDiscover:
        responseType = DhcpOffer;
        break;
    case DhcpRequest:
        responseType = DhcpAck;
        break;
    default:
        return std::nullopt; // RELEASE/DECLINE/INFORM and unknowns need no lease reply.
    }

    std::vector<std::uint8_t> reply(BootpFixedSize, 0);
    reply[0] = 2; // BOOTREPLY.
    reply[1] = 1; // htype: Ethernet.
    reply[2] = 6; // hlen.
    for (std::size_t i = 4; i < 8; ++i)
        reply[i] = request[i]; // xid.
    for (std::size_t i = 10; i < 12; ++i)
        reply[i] = request[i]; // flags (preserve broadcast bit).
    m_config.offeredIp.toBe(reply, 16); // yiaddr.
    m_config.serverIp.toBe(reply, 20); // siaddr.
    for (std::size_t i = 24; i < 28; ++i)
        reply[i] = request[i]; // giaddr.
    for (std::size_t i = 28; i < 44; ++i)
        reply[i] = request[i]; // chaddr (16 bytes).

    reply.push_back(static_cast<std::uint8_t>(MagicCookie >> 24));
    reply.push_back(static_cast<std::uint8_t>(MagicCookie >> 16));
    reply.push_back(static_cast<std::uint8_t>(MagicCookie >> 8));
    reply.push_back(static_cast<std::uint8_t>(MagicCookie));

    const std::array<std::uint8_t, 1> messageType { responseType };
    appendOption(reply, OptionMessageType, messageType);
    appendIpOption(reply, OptionServerId, m_config.serverIp);
    const std::array<std::uint8_t, 4> lease {
        static_cast<std::uint8_t>(m_config.leaseSeconds >> 24), static_cast<std::uint8_t>(m_config.leaseSeconds >> 16),
        static_cast<std::uint8_t>(m_config.leaseSeconds >> 8), static_cast<std::uint8_t>(m_config.leaseSeconds)
    };
    appendOption(reply, OptionLeaseTime, lease);
    appendIpOption(reply, OptionSubnetMask, m_config.netmask);
    appendIpOption(reply, OptionRouter, m_config.router);
    appendIpOption(reply, OptionDnsServer, m_config.dnsServer);
    reply.push_back(OptionEnd);

    return reply;
}

} // namespace tinyvmm
