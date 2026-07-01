#pragma once

#include "core/net/NetworkProtocols.h"

#include <cstddef>
#include <cstdint>
#include <span>

namespace tinyvmm {

// The 4-tuple identifying a NAT flow, from the guest's point of view: its own
// address/port and the external peer it is talking to. Used to key both the UDP
// binding table and the TCP connection table.
struct FlowKey {
    Ipv4Address guestIp;
    std::uint16_t guestPort { 0 };
    Ipv4Address remoteIp;
    std::uint16_t remotePort { 0 };

    bool operator==(const FlowKey&) const = default;
};

struct FlowKeyHash {
    [[nodiscard]] std::size_t operator()(const FlowKey& key) const
    {
        // Mix the four fields with a 64-bit variant of the FNV-1a constants.
        std::uint64_t hash = 1469598103934665603ull;
        const auto mix = [&hash](std::uint64_t value) {
            hash = (hash ^ value) * 1099511628211ull;
        };
        mix(key.guestIp.value);
        mix(key.remoteIp.value);
        mix((static_cast<std::uint64_t>(key.guestPort) << 16) | key.remotePort);
        return static_cast<std::size_t>(hash ^ (hash >> 32));
    }
};

// The Ethernet endpoints of a synthesised guest-bound frame: the guest's MAC as
// destination and the virtual gateway's MAC as source.
struct LinkEndpoints {
    MacAddress destination;
    MacAddress source;
};

// Sink for guest-bound Ethernet frames that lets a flow build straight into a
// pooled receive slot with no per-frame allocation or copy. The engine implements
// it (each slot is prefixed with a virtio-net header and queued to the guest's
// receive virtqueue); TCP/UDP flow handlers reserve a slot, write their frame into
// it, and commit, without knowing how delivery works. Exactly one reservation may
// be outstanding at a time (the engine's frame path is single-threaded).
class GuestFrameSink {
public:
    virtual ~GuestFrameSink() = default;

    // Reserve a writable Ethernet-frame region (at least MaxEthernetFrame bytes),
    // or an empty span when the receive backlog is full (the caller drops the
    // frame). Must be paired with commitFrame().
    [[nodiscard]] virtual std::span<std::uint8_t> reserveFrame() = 0;

    // Publish the reserved frame with ethernetLength bytes written, or discard it
    // when ethernetLength is 0.
    virtual void commitFrame(std::size_t ethernetLength) = 0;
};

} // namespace tinyvmm
