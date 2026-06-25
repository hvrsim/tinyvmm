#include "devices/acpi/AcpiPm.h"

#include "core/AcpiPlatform.h"
#include "core/GuestExit.h"

namespace tinyvmm {

namespace {
    constexpr std::uint64_t AcpiTimerFrequencyHz = 3579545;
    constexpr std::uint32_t AcpiTimerMask = (1u << 24) - 1;
} // namespace

AcpiPm::AcpiPm()
    : m_startTime(std::chrono::steady_clock::now())
{
}

std::uint32_t AcpiPm::ioRead(std::uint16_t port, std::uint8_t)
{
    if (port >= AcpiPmTimerPort && port <= AcpiPmLastPort)
        return timerValue() >> ((port - AcpiPmTimerPort) * 8);

    // The sleep-status register reports no pending wake event; nothing else is
    // readable. The guest powers off before it would observe a status change.
    return 0;
}

void AcpiPm::ioWrite(std::uint16_t port, std::uint8_t, std::uint32_t value)
{
    if (port == AcpiPmSleepControlPort) {
        if (value & AcpiPmSleepEnable)
            throw GuestExitRequested { 0 };
        return;
    }

    if (port == AcpiPmResetPort && (value & 0xff) == AcpiPmResetValue)
        throw GuestExitRequested { 0 };
}

std::uint32_t AcpiPm::timerValue() const
{
    const auto elapsed = std::chrono::steady_clock::now() - m_startTime;
    const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count();
    return static_cast<std::uint32_t>((static_cast<std::uint64_t>(nanoseconds) * AcpiTimerFrequencyHz / 1'000'000'000ull) & AcpiTimerMask);
}

} // namespace tinyvmm
