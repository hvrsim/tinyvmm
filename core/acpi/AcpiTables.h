#pragma once

#include "core/SerialPort.h"

#include <array>
#include <cstdint>

namespace tinyvmm {

class GuestMemory;

inline constexpr std::uint64_t AcpiRegionAddress = 0x9000;
inline constexpr std::uint64_t AcpiRegionSize = 0x1000;
inline constexpr std::uint64_t AcpiRsdpAddress = AcpiRegionAddress;

void writeAcpiTables(GuestMemory& memory, const std::array<bool, X86SerialPortCount>& serialPorts, std::uint32_t cpuCount);

} // namespace tinyvmm
