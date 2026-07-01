#pragma once

#include "platform/BlockDevice.h"

#include <cstdint>
#include <memory>
#include <string_view>

namespace tinyvmm {

// Creates the best available host block backend for a disk image. Today the only
// backend is positioned file I/O (preadv/pwritev), but this factory is the single
// seam where an accelerated backend plugs in without touching the device model or
// the BlockPool: a Linux io_uring backend and a Windows IO Ring backend would be
// selected here (by host capability, and optionally a config hint) and returned
// as a BlockDevice. The returned device must be safe to call concurrently from
// the BlockPool's worker threads.
[[nodiscard]] std::unique_ptr<BlockDevice> createBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize);

} // namespace tinyvmm
