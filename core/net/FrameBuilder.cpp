#include "core/net/FrameBuilder.h"

#include <algorithm>

namespace tinyvmm {

namespace {

    constexpr std::size_t Ipv4Offset = EthernetHeader::Size;
    constexpr std::size_t TransportOffset = EthernetHeader::Size + Ipv4Header::MinSize;

    void writeEthernet(std::span<std::uint8_t> frame, const LinkEndpoints& link, EtherType type)
    {
        EthernetHeader { link.destination, link.source, static_cast<std::uint16_t>(type) }.write(frame);
    }

    // Stamps the IPv4 header for a frame whose transport payload occupies
    // transportLength bytes starting at TransportOffset.
    void writeIpv4(std::span<std::uint8_t> frame, Ipv4Address sourceIp, Ipv4Address destinationIp,
        IpProtocol protocol, std::size_t transportLength, std::uint16_t identification,
        std::uint16_t fragmentOffset, bool moreFragments)
    {
        Ipv4Header ip;
        ip.totalLength = static_cast<std::uint16_t>(Ipv4Header::MinSize + transportLength);
        ip.identification = identification;
        ip.protocol = static_cast<std::uint8_t>(protocol);
        ip.source = sourceIp;
        ip.destination = destinationIp;
        ip.fragmentOffset = fragmentOffset;
        ip.moreFragments = moreFragments;
        ip.writeWithChecksum(frame.subspan(Ipv4Offset));
    }

} // namespace

std::size_t writeArpReply(std::span<std::uint8_t> frame, const LinkEndpoints& link, MacAddress senderMac,
    Ipv4Address senderIp, MacAddress targetMac, Ipv4Address targetIp)
{
    writeEthernet(frame, link, EtherType::Arp);
    ArpPacket {
        .operation = static_cast<std::uint16_t>(ArpOperation::Reply),
        .senderMac = senderMac,
        .senderIp = senderIp,
        .targetMac = targetMac,
        .targetIp = targetIp,
    }
        .write(frame.subspan(Ipv4Offset));
    return EthernetHeader::Size + ArpPacket::Size;
}

std::size_t writeIcmpFrame(std::span<std::uint8_t> frame, const LinkEndpoints& link, Ipv4Address sourceIp,
    Ipv4Address destinationIp, std::uint8_t type, std::uint8_t code, std::uint16_t identifier,
    std::uint16_t sequence, std::span<const std::uint8_t> payload, std::uint16_t identification)
{
    const std::span<std::uint8_t> icmp = frame.subspan(TransportOffset, IcmpHeader::Size + payload.size());
    icmp[0] = type;
    icmp[1] = code;
    storeBe16(icmp, 2, 0); // Checksum placeholder.
    storeBe16(icmp, 4, identifier);
    storeBe16(icmp, 6, sequence);
    std::copy(payload.begin(), payload.end(), icmp.begin() + IcmpHeader::Size);
    storeBe16(icmp, 2, internetChecksum(icmp)); // ICMP has no pseudo-header.

    writeEthernet(frame, link, EtherType::Ipv4);
    writeIpv4(frame, sourceIp, destinationIp, IpProtocol::Icmp, icmp.size(), identification, 0, false);
    return TransportOffset + icmp.size();
}

std::size_t writeTcpSegment(std::span<std::uint8_t> frame, const LinkEndpoints& link, Ipv4Address sourceIp,
    std::uint16_t sourcePort, Ipv4Address destinationIp, std::uint16_t destinationPort, std::uint32_t sequence,
    std::uint32_t acknowledgement, std::uint8_t flags, std::uint16_t window, std::size_t payloadLength,
    std::uint16_t identification)
{
    // The payload is already present at frame[TcpPayloadOffset ...]; only stamp headers.
    const std::span<std::uint8_t> tcp = frame.subspan(TransportOffset, TcpHeader::MinSize + payloadLength);
    storeBe16(tcp, 0, sourcePort);
    storeBe16(tcp, 2, destinationPort);
    storeBe32(tcp, 4, sequence);
    storeBe32(tcp, 8, acknowledgement);
    tcp[12] = static_cast<std::uint8_t>((TcpHeader::MinSize / 4) << 4); // Data offset, no options.
    tcp[13] = flags;
    storeBe16(tcp, 14, window);
    storeBe16(tcp, 18, 0); // Urgent pointer.
    storeBe16(tcp, 16, 0); // Checksum placeholder.
    storeBe16(tcp, 16, transportChecksum(sourceIp, destinationIp, IpProtocol::Tcp, tcp));

    writeEthernet(frame, link, EtherType::Ipv4);
    writeIpv4(frame, sourceIp, destinationIp, IpProtocol::Tcp, tcp.size(), identification, 0, false);
    return TransportOffset + tcp.size();
}

std::size_t writeIpv4Fragment(std::span<std::uint8_t> frame, const LinkEndpoints& link, Ipv4Address sourceIp,
    Ipv4Address destinationIp, IpProtocol protocol, std::uint16_t identification, std::uint16_t fragmentOffset,
    bool moreFragments, std::span<const std::uint8_t> payload)
{
    std::copy(payload.begin(), payload.end(), frame.begin() + TransportOffset);
    writeEthernet(frame, link, EtherType::Ipv4);
    writeIpv4(frame, sourceIp, destinationIp, protocol, payload.size(), identification, fragmentOffset, moreFragments);
    return TransportOffset + payload.size();
}

} // namespace tinyvmm
