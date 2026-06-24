#include "devices/acpi/AcpiPm.h"

#include "core/AcpiPlatform.h"
#include "core/GuestExit.h"

namespace tinyvmm {

std::uint32_t AcpiPm::ioRead(std::uint16_t, std::uint8_t)
{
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

} // namespace tinyvmm
