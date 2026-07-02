#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace tinyvmm {

// A scatter/gather segment pointing into guest memory, used for frame I/O
// straight between the guest's virtqueue buffers and the backend (zero-copy for
// the TAP device; the userspace engine parses through them in place).
struct NetSegment {
    std::uint8_t* data { nullptr };
    std::size_t size { 0 };
};

// A pollable host handle (a Linux fd today, a Windows HANDLE/SOCKET later) that a
// backend exposes when it owns a real kernel queue, or InvalidNetworkHandle for a
// backend with no such handle (the userspace engine). This is the seam the future
// vhost-net/irqfd/ioeventfd offload builds on: to move the data path into the
// kernel the TAP queue fd is handed to vhost, the guest's queue kick is wired to
// it through ioeventfd, and completions are delivered back with irqfd — so the
// device model surrenders the queue via this handle instead of running its own
// RX thread and MSI-X injection. Kept as an opaque integer so this portable seam
// never names an OS handle type.
using NetworkNativeHandle = std::intptr_t;
inline constexpr NetworkNativeHandle InvalidNetworkHandle = -1;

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

    // Request that any blocking waits wake and fail/drain quickly during device
    // teardown. The default is a no-op for purely userspace backends.
    virtual void shutdown() { }

    // The backend's pollable host handle, or InvalidNetworkHandle when it has
    // none. Only a backend that owns a real kernel queue (the TAP device) returns
    // a handle; the userspace engine returns InvalidNetworkHandle. See
    // NetworkNativeHandle: this is where vhost-net offload will take the queue.
    [[nodiscard]] virtual NetworkNativeHandle pollHandle() const { return InvalidNetworkHandle; }

    // Whether this backend's data path can be handed to an in-kernel accelerator
    // (vhost-net). True only for a kernel-queue backend; the userspace engine
    // cannot be offloaded and returns false. A future transport consults this to
    // decide whether to wire ioeventfd/irqfd and surrender the queue to vhost
    // instead of servicing it in userspace.
    [[nodiscard]] virtual bool supportsKernelOffload() const { return false; }

    // Whether this backend can consume and produce virtio-net checksum/TSO
    // offload metadata in the virtio-net header. Userspace NAT parses ordinary
    // Ethernet frames, so it must leave these disabled; TAP enables them because
    // the Linux kernel queue consumes the vnet header directly.
    [[nodiscard]] virtual bool supportsVirtioNetOffloads() const { return false; }

protected:
    NetworkBackend() = default;
};

} // namespace tinyvmm
