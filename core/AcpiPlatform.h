#pragma once

#include <cstdint>

namespace tinyvmm {

// I/O ports for the hardware-reduced ACPI power-management registers referenced
// by the FADT (sleep control/status, reset and PM timer). They are shared between
// the FADT builder in core/ and the AcpiPm device under devices/.
inline constexpr std::uint16_t AcpiPmSleepControlPort = 0x600;
inline constexpr std::uint16_t AcpiPmSleepStatusPort = 0x601;
inline constexpr std::uint16_t AcpiPmResetPort = 0x604;
inline constexpr std::uint16_t AcpiPmTimerPort = 0x608;
inline constexpr std::uint16_t AcpiPmLastPort = 0x60b;

// Value the guest writes to the reset register to request a reset.
inline constexpr std::uint8_t AcpiPmResetValue = 0x01;

// SLP_TYP value advertised for S5 (soft-off) via the DSDT \_S5 object. The guest
// writes (AcpiS5SleepType << 2) | SLP_EN to the sleep-control register.
inline constexpr std::uint8_t AcpiS5SleepType = 0x05;

// SLP_EN bit in the sleep-control register.
inline constexpr std::uint8_t AcpiPmSleepEnable = 1u << 5;

} // namespace tinyvmm
