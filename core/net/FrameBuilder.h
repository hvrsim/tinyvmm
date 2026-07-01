#pragma once

#include "core/net/NetworkFlow.h"
#include "core/net/NetworkProtocols.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace tinyvmm {

// Frame builders for the userspace engine. Each writes a complete Ethernet frame
// (no virtio-net header, with correct IPv4 and transport checksums) into the
// caller-provided buffer and returns its length, so the data path builds straight
// into a pooled receive slot with no per-frame heap allocation. They are the
// counterpart to NetworkProtocols' parsers: the engine reverse-engineers inbound
// guest frames and re-synthesises replies here.

// Largest Ethernet frame the builders emit (fits a 1500-byte MTU); a receive slot
// must be at least this large.
constexpr std::size_t MaxEthernetFrame = EthernetHeader::Size + 1500;

// Byte offset of the TCP payload within an Ethernet+IPv4+TCP frame. A caller can
// receive host bytes straight into frame[TcpPayloadOffset ...] and then stamp the
// headers with writeTcpSegment, so a TCP segment reaches the guest with no copy.
constexpr std::size_t TcpPayloadOffset = EthernetHeader::Size + Ipv4Header::MinSize + TcpHeader::MinSize;

[[nodiscard]] std::size_t writeArpReply(std::span<std::uint8_t> frame, const LinkEndpoints& link,
    MacAddress senderMac, Ipv4Address senderIp, MacAddress targetMac, Ipv4Address targetIp);

[[nodiscard]] std::size_t writeIcmpFrame(std::span<std::uint8_t> frame, const LinkEndpoints& link,
    Ipv4Address sourceIp, Ipv4Address destinationIp, std::uint8_t type, std::uint8_t code,
    std::uint16_t identifier, std::uint16_t sequence, std::span<const std::uint8_t> payload,
    std::uint16_t identification);

// Writes a TCP segment whose payload (payloadLength bytes) is already present at
// frame[TcpPayloadOffset ...]. Enables a zero-copy receive: the caller recv()s
// host data straight into the frame, then stamps the headers here.
[[nodiscard]] std::size_t writeTcpSegment(std::span<std::uint8_t> frame, const LinkEndpoints& link,
    Ipv4Address sourceIp, std::uint16_t sourcePort, Ipv4Address destinationIp, std::uint16_t destinationPort,
    std::uint32_t sequence, std::uint32_t acknowledgement, std::uint8_t flags, std::uint16_t window,
    std::size_t payloadLength, std::uint16_t identification);

// Writes one Ethernet+IPv4 fragment carrying raw payload bytes (the first fragment
// already includes the transport header and checksum). Used to split an oversized
// datagram so each frame fits the guest's MTU. fragmentOffset is a byte offset (a
// multiple of 8) into the original transport payload.
[[nodiscard]] std::size_t writeIpv4Fragment(std::span<std::uint8_t> frame, const LinkEndpoints& link,
    Ipv4Address sourceIp, Ipv4Address destinationIp, IpProtocol protocol, std::uint16_t identification,
    std::uint16_t fragmentOffset, bool moreFragments, std::span<const std::uint8_t> payload);

} // namespace tinyvmm
