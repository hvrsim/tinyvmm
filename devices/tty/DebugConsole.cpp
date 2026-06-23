#include "devices/tty/DebugConsole.h"

#include <cstdio>

namespace tinyvmm {

std::uint32_t DebugConsole::ioRead(std::uint16_t, std::uint8_t)
{
    return Port;
}

void DebugConsole::ioWrite(std::uint16_t, std::uint8_t, std::uint32_t value)
{
    std::putc(static_cast<int>(value & 0xff), stdout);
    std::fflush(stdout);
}

} // namespace tinyvmm
