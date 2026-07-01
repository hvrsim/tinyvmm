#pragma once

#include "core/net/NetworkProtocols.h"
#include "platform/NetworkBackend.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace tinyvmm {

// Configuration for the userspace network engine. The defaults mirror QEMU's
// user-mode networking so a guest needs no host-side setup: it DHCPs 10.0.2.15,
// routes through the virtual gateway 10.0.2.2, and resolves via the configured
// DNS server. All traffic is NATed to the host through ordinary sockets.
struct UserspaceNetworkConfig {
    Ipv4Address network { Ipv4Address::fromOctets(10, 0, 2, 0) };
    Ipv4Address netmask { Ipv4Address::fromOctets(255, 255, 255, 0) };
    Ipv4Address gateway { Ipv4Address::fromOctets(10, 0, 2, 2) };
    Ipv4Address guest { Ipv4Address::fromOctets(10, 0, 2, 15) }; // DHCP lease.
    Ipv4Address dnsServer { Ipv4Address::fromOctets(8, 8, 8, 8) }; // Handed to the guest via DHCP.
    MacAddress gatewayMac { { 0x02, 0x54, 0x00, 0x12, 0x35, 0x00 } };
    std::uint32_t leaseSeconds { 86400 };
};

// Variant 1 of the network subsystem: the portable emulation engine. It presents
// the same per-queue NetworkBackend seam as the TAP device, but instead of a
// kernel queue it terminates the guest's virtio-net link in userspace — parsing
// its Ethernet/ARP/IPv4/ICMP/UDP/TCP frames, answering ARP and DHCP, replying to
// gateway pings, and NATing UDP/TCP flows onto ordinary host sockets. Because it
// only ever uses the portable HostSocket seam, the whole engine runs unchanged on
// any host (a Windows port just supplies the Winsock HostSocket implementation).
//
// Creates queueCount backends that share one engine; receive traffic is delivered
// on the first queue. Unlike the TAP backend nothing here can be offloaded to
// vhost-net, so the backends report supportsKernelOffload() == false.
[[nodiscard]] std::vector<std::unique_ptr<NetworkBackend>> createUserspaceNetworkBackends(
    const UserspaceNetworkConfig& config, std::uint16_t queueCount);

} // namespace tinyvmm
