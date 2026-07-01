#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

// Portable, host-agnostic wire-format toolkit for the userspace network engine.
// It deliberately depends on nothing OS-specific (no <arpa/inet.h>, no sockets):
// byte order is done by hand so this whole unit compiles unchanged on any host,
// which is what lets the emulation engine live in core/ and a Windows port reuse
// it verbatim. Everything parses and builds Ethernet/ARP/IPv4/ICMP/UDP/TCP by
// explicit offset, so there is no reinterpret_cast of packed structs over guest
// buffers (no aliasing or alignment traps).

namespace tinyvmm {

// ---- Big-endian (network order) load/store over raw byte spans. ----

[[nodiscard]] inline std::uint16_t loadBe16(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    return static_cast<std::uint16_t>((static_cast<std::uint16_t>(bytes[offset]) << 8)
        | static_cast<std::uint16_t>(bytes[offset + 1]));
}

[[nodiscard]] inline std::uint32_t loadBe32(std::span<const std::uint8_t> bytes, std::size_t offset)
{
    return (static_cast<std::uint32_t>(bytes[offset]) << 24)
        | (static_cast<std::uint32_t>(bytes[offset + 1]) << 16)
        | (static_cast<std::uint32_t>(bytes[offset + 2]) << 8)
        | static_cast<std::uint32_t>(bytes[offset + 3]);
}

inline void storeBe16(std::span<std::uint8_t> bytes, std::size_t offset, std::uint16_t value)
{
    bytes[offset] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 1] = static_cast<std::uint8_t>(value);
}

inline void storeBe32(std::span<std::uint8_t> bytes, std::size_t offset, std::uint32_t value)
{
    bytes[offset] = static_cast<std::uint8_t>(value >> 24);
    bytes[offset + 1] = static_cast<std::uint8_t>(value >> 16);
    bytes[offset + 2] = static_cast<std::uint8_t>(value >> 8);
    bytes[offset + 3] = static_cast<std::uint8_t>(value);
}

// ---- Addresses. ----

struct MacAddress {
    std::array<std::uint8_t, 6> bytes {};

    [[nodiscard]] bool isBroadcast() const;
    [[nodiscard]] bool isMulticast() const { return (bytes[0] & 0x01) != 0; }
    [[nodiscard]] bool isZero() const;
    [[nodiscard]] static MacAddress broadcast();
    [[nodiscard]] static MacAddress fromSpan(std::span<const std::uint8_t> source);
    void toSpan(std::span<std::uint8_t> destination) const;
    [[nodiscard]] std::string toString() const;

    bool operator==(const MacAddress&) const = default;
};

struct Ipv4Address {
    std::uint32_t value { 0 }; // Host byte order.

    [[nodiscard]] static constexpr Ipv4Address fromOctets(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d)
    {
        return Ipv4Address { (static_cast<std::uint32_t>(a) << 24) | (static_cast<std::uint32_t>(b) << 16)
            | (static_cast<std::uint32_t>(c) << 8) | static_cast<std::uint32_t>(d) };
    }
    [[nodiscard]] static Ipv4Address fromBe(std::span<const std::uint8_t> bytes, std::size_t offset) { return Ipv4Address { loadBe32(bytes, offset) }; }
    void toBe(std::span<std::uint8_t> bytes, std::size_t offset) const { storeBe32(bytes, offset, value); }
    [[nodiscard]] bool isBroadcast() const { return value == 0xffffffffu; }
    [[nodiscard]] bool isMulticast() const { return (value & 0xf0000000u) == 0xe0000000u; }
    [[nodiscard]] bool inSubnet(Ipv4Address network, Ipv4Address mask) const { return (value & mask.value) == (network.value & mask.value); }
    [[nodiscard]] std::string toString() const;

    bool operator==(const Ipv4Address&) const = default;
};

// ---- Ethernet / EtherType. ----

enum class EtherType : std::uint16_t {
    Ipv4 = 0x0800,
    Arp = 0x0806,
};

struct EthernetHeader {
    static constexpr std::size_t Size = 14;

    MacAddress destination;
    MacAddress source;
    std::uint16_t etherType { 0 };

    [[nodiscard]] static std::optional<EthernetHeader> parse(std::span<const std::uint8_t> frame);
    void write(std::span<std::uint8_t> frame) const;
};

// ---- ARP (IPv4-over-Ethernet only). ----

enum class ArpOperation : std::uint16_t {
    Request = 1,
    Reply = 2,
};

struct ArpPacket {
    static constexpr std::size_t Size = 28;

    std::uint16_t operation { 0 };
    MacAddress senderMac;
    Ipv4Address senderIp;
    MacAddress targetMac;
    Ipv4Address targetIp;

    [[nodiscard]] static std::optional<ArpPacket> parse(std::span<const std::uint8_t> payload);
    void write(std::span<std::uint8_t> payload) const;
};

// ---- IPv4. ----

enum class IpProtocol : std::uint8_t {
    Icmp = 1,
    Tcp = 6,
    Udp = 17,
};

struct Ipv4Header {
    static constexpr std::size_t MinSize = 20;

    std::uint8_t headerLength { MinSize }; // Bytes.
    std::uint16_t totalLength { 0 };
    std::uint16_t identification { 0 };
    std::uint8_t protocol { 0 };
    std::uint8_t timeToLive { 64 };
    Ipv4Address source;
    Ipv4Address destination;
    bool moreFragments { false };
    std::uint16_t fragmentOffset { 0 };

    [[nodiscard]] static std::optional<Ipv4Header> parse(std::span<const std::uint8_t> packet);
    // Serialises a 20-byte header (no options) with a correct header checksum.
    void writeWithChecksum(std::span<std::uint8_t> packet) const;
    [[nodiscard]] bool isFragmented() const { return moreFragments || fragmentOffset != 0; }
};

// ---- ICMP. ----

enum class IcmpType : std::uint8_t {
    EchoReply = 0,
    EchoRequest = 8,
};

struct IcmpHeader {
    static constexpr std::size_t Size = 8;

    std::uint8_t type { 0 };
    std::uint8_t code { 0 };
    std::uint16_t identifier { 0 };
    std::uint16_t sequence { 0 };

    [[nodiscard]] static std::optional<IcmpHeader> parse(std::span<const std::uint8_t> payload);
};

// ---- UDP. ----

struct UdpHeader {
    static constexpr std::size_t Size = 8;

    std::uint16_t sourcePort { 0 };
    std::uint16_t destinationPort { 0 };
    std::uint16_t length { 0 }; // Header + payload.

    [[nodiscard]] static std::optional<UdpHeader> parse(std::span<const std::uint8_t> payload);
};

// ---- TCP. ----

namespace TcpFlag {
    constexpr std::uint8_t Fin = 0x01;
    constexpr std::uint8_t Syn = 0x02;
    constexpr std::uint8_t Rst = 0x04;
    constexpr std::uint8_t Psh = 0x08;
    constexpr std::uint8_t Ack = 0x10;
} // namespace TcpFlag

struct TcpHeader {
    static constexpr std::size_t MinSize = 20;

    std::uint16_t sourcePort { 0 };
    std::uint16_t destinationPort { 0 };
    std::uint32_t sequence { 0 };
    std::uint32_t acknowledgement { 0 };
    std::uint8_t dataOffset { MinSize }; // Bytes.
    std::uint8_t flags { 0 };
    std::uint16_t window { 0 };

    [[nodiscard]] static std::optional<TcpHeader> parse(std::span<const std::uint8_t> segment);
    [[nodiscard]] bool hasFlag(std::uint8_t flag) const { return (flags & flag) != 0; }
};

// ---- Checksums. ----

// Incremental one's-complement (RFC 1071) accumulator. Feed the pseudo-header
// and payload spans, then finish() folds and inverts to the on-wire value.
class InternetChecksum {
public:
    void add(std::span<const std::uint8_t> bytes);
    void addBe16(std::uint16_t value);
    void addBe32(std::uint32_t value);
    [[nodiscard]] std::uint16_t finish() const;

private:
    std::uint32_t m_sum { 0 };
    bool m_pendingHighByte { false };
    std::uint8_t m_highByte { 0 };
};

[[nodiscard]] std::uint16_t internetChecksum(std::span<const std::uint8_t> bytes);

// Checksum for a TCP/UDP segment given its IPv4 pseudo-header fields. transport
// spans the full transport header + payload (with its own checksum field zeroed).
[[nodiscard]] std::uint16_t transportChecksum(
    Ipv4Address source, Ipv4Address destination, IpProtocol protocol, std::span<const std::uint8_t> transport);

} // namespace tinyvmm
