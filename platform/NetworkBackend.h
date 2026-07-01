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
    [[nodiscard]] virtual std::uint16_t virtioNetHeaderSize() const = 0;
    [[nodiscard]] virtual std::size_t read(std::span<std::uint8_t> packet) = 0;
    [[nodiscard]] virtual bool write(std::span<const std::uint8_t> packet) = 0;

    // Block until a received frame is available to read()/readv(), or until
    // timeoutMilliseconds elapses. This hides the host wakeup primitive from the
    // device model (a pollable fd on Linux, a wait handle on Windows), so a
    // virtio-net RX loop never touches OS-specific descriptors.
    virtual void waitReadable(int timeoutMilliseconds) = 0;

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

// Creates one NetworkBackend per queue (queueCount backends bound to a single
// host interface) for a queue-per-core virtio-net. This is the host-network seam:
// the Linux backend is a multiqueue TAP today, and a Windows backend (e.g.
// wintun) would plug in here behind the same signature.
[[nodiscard]] std::vector<std::unique_ptr<NetworkBackend>> createNetworkBackends(
    std::string_view interfaceName, std::uint16_t queueCount);

} // namespace tinyvmm
