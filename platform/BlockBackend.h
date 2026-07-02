#pragma once

#include "platform/BlockDevice.h"

#include <cstdint>
#include <memory>
#include <string_view>

namespace tinyvmm {

// Creates the best available host block backend for a disk image. Linux selects
// io_uring when the kernel permits it, Windows selects IO Ring when the SDK and
// runtime expose it, and both hosts fall back to positioned file I/O. The
// returned device must be safe to call concurrently from the BlockPool's worker
// threads.
[[nodiscard]] std::unique_ptr<BlockDevice> createBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize);

} // namespace tinyvmm
