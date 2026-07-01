#pragma once

#include "core/net/NetworkProtocols.h"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace tinyvmm {

// The lease and options the virtual DHCP server hands the guest so it configures
// itself with no host-side setup, mirroring QEMU's user-mode defaults.
struct DhcpConfig {
    Ipv4Address serverIp; // siaddr / server identifier (the gateway).
    Ipv4Address offeredIp; // yiaddr handed to the guest.
    Ipv4Address netmask;
    Ipv4Address router; // Usually the gateway.
    Ipv4Address dnsServer;
    std::uint32_t leaseSeconds { 86400 };
};

// A minimal BOOTP/DHCP server. It answers a DISCOVER with an OFFER and a REQUEST
// with an ACK for the single configured lease; anything else yields no reply.
// This is pure wire-format logic with no host dependencies, so it is trivially
// testable and identical across platforms.
class DhcpServer {
public:
    explicit DhcpServer(const DhcpConfig& config)
        : m_config(config)
    {
    }

    // Given the UDP payload of a client DHCP message, returns the UDP payload of
    // the reply to send back, or nullopt if the message needs no response.
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> handle(std::span<const std::uint8_t> request) const;

private:
    DhcpConfig m_config;
};

} // namespace tinyvmm
