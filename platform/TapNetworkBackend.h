#pragma once

#include "platform/NetworkBackend.h"

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace tinyvmm {

// Variant 2 of the network subsystem: the high-performance Linux backend. Opens
// one queue of an IFF_MULTI_QUEUE TAP interface per virtio-net queue pair and
// moves frames zero-copy straight between guest virtqueue buffers and the kernel
// via readv/writev, with the vnet header and checksum/TSO offloads enabled. Each
// TAP queue exposes its fd through pollHandle() and reports supportsKernelOffload
// so a future vhost-net path can take it over (see NetworkBackend).
//
// Creates one backend per queue (up to queueCount) bound to interfaceName. If the
// interface is not multiqueue-capable it degrades to a single queue. This factory
// is compiled only on Linux; a Windows host would provide its own kernel-queue
// backend (e.g. wintun) behind the same NetworkBackend seam.
[[nodiscard]] std::vector<std::unique_ptr<NetworkBackend>> createTapNetworkBackends(
    std::string_view interfaceName, std::uint16_t queueCount);

} // namespace tinyvmm
