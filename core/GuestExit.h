#pragma once

#include <cstdint>

namespace tinyvmm {

// Thrown by a device to request that the guest stop running and the VM shut down
// cleanly (e.g. a test payload signalling completion via the debug-exit port).
struct GuestExitRequested {
    std::uint32_t code { 0 };
};

} // namespace tinyvmm
