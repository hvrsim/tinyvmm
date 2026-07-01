#pragma once

#include <cstddef>
#include <cstdint>

namespace tinyvmm {

// A contiguous slice of host memory exposed to the guest at a fixed guest
// physical address. Read-only regions (e.g. firmware) trap guest writes.
struct MemoryRegion {
    std::uint64_t guestPhysicalBase { 0 };
    std::uint8_t* hostData { nullptr };
    std::size_t size { 0 };
    bool readOnly { false };
};

} // namespace tinyvmm
