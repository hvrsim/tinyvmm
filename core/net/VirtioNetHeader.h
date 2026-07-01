#pragma once

#include <cstddef>
#include <cstdint>

// The virtio-net per-frame header (struct virtio_net_hdr[_mrg_rxbuf], virtio 1.x
// 5.1.6). Reverse-engineering a guest frame starts here: transmit segments arrive
// as [virtio_net_hdr][Ethernet frame], so the engine skips this header to reach
// the Ethernet payload, and on receive it prepends a zeroed header (no offloads
// on the userspace path) in front of the synthesised frame.

namespace tinyvmm {

// Modern layout (VIRTIO_NET_F_MRG_RXBUF / VERSION_1): 12 bytes, including the
// trailing num_buffers field the emulation engine leaves at 1.
constexpr std::size_t ModernVirtioNetHeaderSize = 12;

namespace VirtioNetHeaderFlag {
    constexpr std::uint8_t NeedsChecksum = 0x01; // VIRTIO_NET_HDR_F_NEEDS_CSUM.
    constexpr std::uint8_t DataValid = 0x02; // VIRTIO_NET_HDR_F_DATA_VALID.
} // namespace VirtioNetHeaderFlag

namespace VirtioNetGso {
    constexpr std::uint8_t None = 0; // VIRTIO_NET_HDR_GSO_NONE.
} // namespace VirtioNetGso

} // namespace tinyvmm
