#pragma once

#include <cstdint>

namespace tinyvmm {

// Transport and ring feature bits (virtio 1.2). Only the subset tinyvmm models is
// defined here; everything is expressed as a 64-bit mask so the >=32 transport
// features sit in the upper dword the way the modern PCI common config exposes
// them (feature_select 0 vs 1).
namespace VirtioFeature {

    constexpr std::uint64_t IndirectDesc = std::uint64_t { 1 } << 28; // VIRTIO_RING_F_INDIRECT_DESC
    constexpr std::uint64_t EventIdx = std::uint64_t { 1 } << 29; // VIRTIO_RING_F_EVENT_IDX
    constexpr std::uint64_t Version1 = std::uint64_t { 1 } << 32; // VIRTIO_F_VERSION_1
    constexpr std::uint64_t RingPacked = std::uint64_t { 1 } << 34; // VIRTIO_F_RING_PACKED
    constexpr std::uint64_t InOrder = std::uint64_t { 1 } << 35; // VIRTIO_F_IN_ORDER
    constexpr std::uint64_t NotificationData = std::uint64_t { 1 } << 38; // VIRTIO_F_NOTIFICATION_DATA
    constexpr std::uint64_t RingReset = std::uint64_t { 1 } << 40; // VIRTIO_F_RING_RESET

    // The performance-oriented ring features every tinyvmm virtio device offers on
    // top of its own device-specific bits.
    constexpr std::uint64_t ModernRing = Version1 | IndirectDesc | EventIdx | RingPacked
        | InOrder | NotificationData | RingReset;

} // namespace VirtioFeature

// Descriptor flags. The low three are shared by split and packed layouts; AVAIL
// and USED are the packed wrap-counter bits the device and driver toggle in the
// single descriptor ring.
namespace VirtqDescFlag {

    constexpr std::uint16_t Next = 1 << 0; // Buffer continues into the next descriptor.
    constexpr std::uint16_t Write = 1 << 1; // Device-writable (otherwise driver-readable).
    constexpr std::uint16_t Indirect = 1 << 2; // Points at an indirect descriptor table.
    constexpr std::uint16_t Avail = 1 << 7; // Packed: available wrap bit.
    constexpr std::uint16_t Used = 1 << 15; // Packed: used wrap bit.

} // namespace VirtqDescFlag

// Split-ring suppression flags (in the avail/used ring "flags" word). Ignored when
// EVENT_IDX is negotiated, where the used_event/avail_event indices are used.
namespace VirtqRingFlag {

    constexpr std::uint16_t AvailNoInterrupt = 1; // Driver: do not interrupt me.
    constexpr std::uint16_t UsedNoNotify = 1; // Device: driver need not notify.

} // namespace VirtqRingFlag

// Packed-ring event suppression "flags" word (in the driver/device event areas).
namespace VirtqPackedEvent {

    constexpr std::uint16_t Enable = 0x0; // Always notify.
    constexpr std::uint16_t Disable = 0x1; // Never notify.
    constexpr std::uint16_t Desc = 0x2; // Notify at the off_wrap descriptor (EVENT_IDX).

} // namespace VirtqPackedEvent

} // namespace tinyvmm
