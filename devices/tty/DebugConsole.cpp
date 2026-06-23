#include "devices/tty/DebugConsole.h"

namespace tinyvmm {

DebugConsole::DebugConsole(std::FILE* output)
    : m_output(output)
{
}

std::uint32_t DebugConsole::ioRead(std::uint16_t, std::uint8_t)
{
    return PresenceMagic;
}

void DebugConsole::ioWrite(std::uint16_t, std::uint8_t, std::uint32_t value)
{
    std::putc(static_cast<int>(value & 0xff), m_output);
    std::fflush(m_output);
}

} // namespace tinyvmm
