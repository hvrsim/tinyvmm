#include "core/net/NetworkProtocols.h"

#include <cstdio>

namespace tinyvmm {

bool MacAddress::isBroadcast() const
{
    for (std::uint8_t byte : bytes) {
        if (byte != 0xff)
            return false;
    }
    return true;
}

bool MacAddress::isZero() const
{
    for (std::uint8_t byte : bytes) {
        if (byte != 0)
            return false;
    }
    return true;
}

MacAddress MacAddress::broadcast()
{
    return MacAddress { { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff } };
}

MacAddress MacAddress::fromSpan(std::span<const std::uint8_t> source)
{
    MacAddress mac;
    for (std::size_t i = 0; i < mac.bytes.size() && i < source.size(); ++i)
        mac.bytes[i] = source[i];
    return mac;
}

void MacAddress::toSpan(std::span<std::uint8_t> destination) const
{
    for (std::size_t i = 0; i < bytes.size() && i < destination.size(); ++i)
        destination[i] = bytes[i];
}

std::string MacAddress::toString() const
{
    char buffer[18];
    std::snprintf(buffer, sizeof(buffer), "%02x:%02x:%02x:%02x:%02x:%02x",
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]);
    return buffer;
}

std::string Ipv4Address::toString() const
{
    char buffer[16];
    std::snprintf(buffer, sizeof(buffer), "%u.%u.%u.%u",
        static_cast<unsigned>((value >> 24) & 0xff), static_cast<unsigned>((value >> 16) & 0xff),
        static_cast<unsigned>((value >> 8) & 0xff), static_cast<unsigned>(value & 0xff));
    return buffer;
}

std::optional<EthernetHeader> EthernetHeader::parse(std::span<const std::uint8_t> frame)
{
    if (frame.size() < Size)
        return std::nullopt;
    EthernetHeader header;
    header.destination = MacAddress::fromSpan(frame.subspan(0, 6));
    header.source = MacAddress::fromSpan(frame.subspan(6, 6));
    header.etherType = loadBe16(frame, 12);
    return header;
}

void EthernetHeader::write(std::span<std::uint8_t> frame) const
{
    destination.toSpan(frame.subspan(0, 6));
    source.toSpan(frame.subspan(6, 6));
    storeBe16(frame, 12, etherType);
}

std::optional<ArpPacket> ArpPacket::parse(std::span<const std::uint8_t> payload)
{
    if (payload.size() < Size)
        return std::nullopt;
    // Only IPv4-over-Ethernet ARP: htype=1, ptype=0x0800, hlen=6, plen=4.
    if (loadBe16(payload, 0) != 1 || loadBe16(payload, 2) != static_cast<std::uint16_t>(EtherType::Ipv4)
        || payload[4] != 6 || payload[5] != 4)
        return std::nullopt;
    ArpPacket packet;
    packet.operation = loadBe16(payload, 6);
    packet.senderMac = MacAddress::fromSpan(payload.subspan(8, 6));
    packet.senderIp = Ipv4Address::fromBe(payload, 14);
    packet.targetMac = MacAddress::fromSpan(payload.subspan(18, 6));
    packet.targetIp = Ipv4Address::fromBe(payload, 24);
    return packet;
}

void ArpPacket::write(std::span<std::uint8_t> payload) const
{
    storeBe16(payload, 0, 1); // htype: Ethernet.
    storeBe16(payload, 2, static_cast<std::uint16_t>(EtherType::Ipv4));
    payload[4] = 6; // hlen.
    payload[5] = 4; // plen.
    storeBe16(payload, 6, operation);
    senderMac.toSpan(payload.subspan(8, 6));
    senderIp.toBe(payload, 14);
    targetMac.toSpan(payload.subspan(18, 6));
    targetIp.toBe(payload, 24);
}

std::optional<Ipv4Header> Ipv4Header::parse(std::span<const std::uint8_t> packet)
{
    if (packet.size() < MinSize)
        return std::nullopt;
    const std::uint8_t versionAndIhl = packet[0];
    if ((versionAndIhl >> 4) != 4)
        return std::nullopt;
    const std::size_t headerBytes = static_cast<std::size_t>(versionAndIhl & 0x0f) * 4;
    if (headerBytes < MinSize || headerBytes > packet.size())
        return std::nullopt;

    Ipv4Header header;
    header.headerLength = static_cast<std::uint8_t>(headerBytes);
    header.totalLength = loadBe16(packet, 2);
    header.identification = loadBe16(packet, 4);
    const std::uint16_t flagsAndOffset = loadBe16(packet, 6);
    header.moreFragments = (flagsAndOffset & 0x2000) != 0;
    header.fragmentOffset = static_cast<std::uint16_t>((flagsAndOffset & 0x1fff) * 8);
    header.timeToLive = packet[8];
    header.protocol = packet[9];
    header.source = Ipv4Address::fromBe(packet, 12);
    header.destination = Ipv4Address::fromBe(packet, 16);
    return header;
}

void Ipv4Header::writeWithChecksum(std::span<std::uint8_t> packet) const
{
    packet[0] = 0x45; // Version 4, IHL 5 (no options).
    packet[1] = 0; // DSCP/ECN.
    storeBe16(packet, 2, totalLength);
    storeBe16(packet, 4, identification);
    // An atomic datagram sets Don't-Fragment; a fragment carries its MF bit and
    // 8-byte offset instead.
    const bool fragmented = moreFragments || fragmentOffset != 0;
    const std::uint16_t flagsAndOffset = fragmented
        ? static_cast<std::uint16_t>((moreFragments ? 0x2000 : 0) | ((fragmentOffset / 8) & 0x1fff))
        : 0x4000;
    storeBe16(packet, 6, flagsAndOffset);
    packet[8] = timeToLive;
    packet[9] = protocol;
    storeBe16(packet, 10, 0); // Checksum placeholder.
    source.toBe(packet, 12);
    destination.toBe(packet, 16);
    storeBe16(packet, 10, internetChecksum(packet.subspan(0, MinSize)));
}

std::optional<IcmpHeader> IcmpHeader::parse(std::span<const std::uint8_t> payload)
{
    if (payload.size() < Size)
        return std::nullopt;
    IcmpHeader header;
    header.type = payload[0];
    header.code = payload[1];
    header.identifier = loadBe16(payload, 4);
    header.sequence = loadBe16(payload, 6);
    return header;
}

std::optional<UdpHeader> UdpHeader::parse(std::span<const std::uint8_t> payload)
{
    if (payload.size() < Size)
        return std::nullopt;
    UdpHeader header;
    header.sourcePort = loadBe16(payload, 0);
    header.destinationPort = loadBe16(payload, 2);
    header.length = loadBe16(payload, 4);
    return header;
}

std::optional<TcpHeader> TcpHeader::parse(std::span<const std::uint8_t> segment)
{
    if (segment.size() < MinSize)
        return std::nullopt;
    const std::size_t dataOffsetBytes = static_cast<std::size_t>((segment[12] >> 4) & 0x0f) * 4;
    if (dataOffsetBytes < MinSize || dataOffsetBytes > segment.size())
        return std::nullopt;
    TcpHeader header;
    header.sourcePort = loadBe16(segment, 0);
    header.destinationPort = loadBe16(segment, 2);
    header.sequence = loadBe32(segment, 4);
    header.acknowledgement = loadBe32(segment, 8);
    header.dataOffset = static_cast<std::uint8_t>(dataOffsetBytes);
    header.flags = segment[13];
    header.window = loadBe16(segment, 14);
    return header;
}

void InternetChecksum::add(std::span<const std::uint8_t> bytes)
{
    std::size_t index = 0;
    if (m_pendingHighByte && !bytes.empty()) {
        m_sum += static_cast<std::uint32_t>((m_highByte << 8) | bytes[0]);
        m_pendingHighByte = false;
        index = 1;
    }
    for (; index + 1 < bytes.size(); index += 2)
        m_sum += static_cast<std::uint32_t>((bytes[index] << 8) | bytes[index + 1]);
    if (index < bytes.size()) {
        m_highByte = bytes[index];
        m_pendingHighByte = true;
    }
}

void InternetChecksum::addBe16(std::uint16_t value)
{
    const std::array<std::uint8_t, 2> bytes { static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value) };
    add(bytes);
}

void InternetChecksum::addBe32(std::uint32_t value)
{
    const std::array<std::uint8_t, 4> bytes {
        static_cast<std::uint8_t>(value >> 24), static_cast<std::uint8_t>(value >> 16),
        static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value)
    };
    add(bytes);
}

std::uint16_t InternetChecksum::finish() const
{
    std::uint32_t sum = m_sum;
    if (m_pendingHighByte)
        sum += static_cast<std::uint32_t>(m_highByte << 8);
    while (sum >> 16)
        sum = (sum & 0xffff) + (sum >> 16);
    return static_cast<std::uint16_t>(~sum);
}

std::uint16_t internetChecksum(std::span<const std::uint8_t> bytes)
{
    InternetChecksum checksum;
    checksum.add(bytes);
    return checksum.finish();
}

std::uint16_t transportChecksum(
    Ipv4Address source, Ipv4Address destination, IpProtocol protocol, std::span<const std::uint8_t> transport)
{
    InternetChecksum checksum;
    checksum.addBe32(source.value);
    checksum.addBe32(destination.value);
    checksum.addBe16(static_cast<std::uint16_t>(protocol));
    checksum.addBe16(static_cast<std::uint16_t>(transport.size()));
    checksum.add(transport);
    return checksum.finish();
}

} // namespace tinyvmm
