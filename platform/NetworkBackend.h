#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tinyvmm {

// A scatter/gather segment pointing into guest memory, used for zero-copy frame
// I/O straight between the guest's virtqueue buffers and the TAP device.
struct NetSegment {
    std::uint8_t* data { nullptr };
    std::size_t size { 0 };
};

class NetworkBackend {
public:
    virtual ~NetworkBackend() = default;

    NetworkBackend(const NetworkBackend&) = delete;
    NetworkBackend& operator=(const NetworkBackend&) = delete;

    [[nodiscard]] virtual std::string_view name() const = 0;
    [[nodiscard]] virtual int descriptor() const = 0;
    [[nodiscard]] virtual std::uint16_t virtioNetHeaderSize() const = 0;
    [[nodiscard]] virtual std::size_t read(std::span<std::uint8_t> packet) = 0;
    [[nodiscard]] virtual bool write(std::span<const std::uint8_t> packet) = 0;

    // Scatter a received frame across segments (preadv-style), or gather a frame
    // from segments and transmit it (pwritev-style), with no intermediate copy.
    [[nodiscard]] virtual std::size_t readv(std::span<const NetSegment> segments) = 0;
    [[nodiscard]] virtual bool writev(std::span<const NetSegment> segments) = 0;

    // Enable or disable this backend's queue in the underlying device. For a
    // multiqueue TAP this attaches/detaches the queue so the kernel only hashes
    // packets to queues the guest has brought up. The default is a no-op.
    virtual void setQueueActive(bool active) { static_cast<void>(active); }

protected:
    NetworkBackend() = default;
};

// A single-queue TAP backend (back-compat convenience).
[[nodiscard]] std::unique_ptr<NetworkBackend> createTapNetworkBackend(std::string_view interfaceName);

// queueCount TAP queues bound to one interface (IFF_MULTI_QUEUE when > 1), one
// NetworkBackend per queue, for a queue-per-core virtio-net.
[[nodiscard]] std::vector<std::unique_ptr<NetworkBackend>> createTapNetworkBackends(
    std::string_view interfaceName, std::uint16_t queueCount);

} // namespace tinyvmm
