#pragma once

#include <cstdint>

namespace tinyvmm {

// I/O ports for the hardware-reduced ACPI power-management registers referenced
// by the FADT (sleep control/status and reset). They are shared between the FADT
// builder and the IsaDevice that implements them.
inline constexpr std::uint16_t AcpiPmSleepControlPort = 0x600;
inline constexpr std::uint16_t AcpiPmSleepStatusPort = 0x601;
inline constexpr std::uint16_t AcpiPmResetPort = 0x604;
inline constexpr std::uint16_t AcpiPmTimerPort = 0x608;
inline constexpr std::uint16_t AcpiPmTimerLastPort = AcpiPmTimerPort + 3;

// Value the guest writes to the reset register to request a reset.
inline constexpr std::uint8_t AcpiPmResetValue = 0x01;

// SLP_TYP value advertised for S5 (soft-off) via the DSDT \_S5 object. The guest
// writes (AcpiS5SleepType << 2) | SLP_EN to the sleep-control register.
inline constexpr std::uint8_t AcpiS5SleepType = 0x05;

// SLP_EN bit in the sleep-control register.
inline constexpr std::uint8_t AcpiPmSleepEnable = 1u << 5;

// x86 interrupt-controller MMIO addresses advertised in the MADT.
inline constexpr std::uint64_t X86LocalApicAddress = 0xfee00000;
inline constexpr std::uint64_t X86IoApicAddress = 0xfec00000;
inline constexpr std::uint64_t X86IoApicSize = 0x1000;

} // namespace tinyvmm
