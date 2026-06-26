#pragma once

#include <cstdint>

namespace tinyvmm {

class GuestMemory;

inline constexpr std::uint64_t AcpiRegionAddress = 0x9000;
inline constexpr std::uint64_t AcpiRegionSize = 0x1000;
inline constexpr std::uint64_t AcpiRsdpAddress = AcpiRegionAddress;

void writeAcpiTables(GuestMemory& memory);

} // namespace tinyvmm
