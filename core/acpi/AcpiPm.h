#pragma once

#include "core/IoDevice.h"

#include <chrono>
#include <cstdint>

namespace tinyvmm {

// The hardware-reduced ACPI power-management device. It implements the sleep
// control/status and reset registers the FADT advertises: a guest entering S5
// (soft-off) or writing the reset value requests a clean VM shutdown via the
// GuestExitRequested mechanism, just like a real machine powering off.
class AcpiPm final : public IoDevice {
public:
    AcpiPm();

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    [[nodiscard]] std::uint32_t timerValue() const;

    std::chrono::steady_clock::time_point m_startTime;
};

} // namespace tinyvmm
