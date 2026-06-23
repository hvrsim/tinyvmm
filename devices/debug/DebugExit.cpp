#include "devices/debug/DebugExit.h"

#include "core/GuestExit.h"

namespace tinyvmm {

std::uint32_t DebugExit::ioRead(std::uint16_t, std::uint8_t)
{
    return 0;
}

void DebugExit::ioWrite(std::uint16_t, std::uint8_t, std::uint32_t value)
{
    throw GuestExitRequested { value };
}

} // namespace tinyvmm
