#include "devices/tty/DebugConsole.h"

#include <algorithm>
#include <array>

namespace tinyvmm {

namespace {

    std::uint32_t accessMask(std::uint8_t size)
    {
        if (size >= 4)
            return 0xffffffffu;
        return (1u << (size * 8)) - 1u;
    }

} // namespace

DebugConsole::DebugConsole(ConsoleOutput& output, Mode mode)
    : m_output(output)
    , m_mode(mode)
{
}

std::uint32_t DebugConsole::ioRead(std::uint16_t, std::uint8_t size)
{
    if (m_mode == Mode::Bochs)
        return PresenceMagic & accessMask(size);
    return accessMask(size);
}

void DebugConsole::ioWrite(std::uint16_t, std::uint8_t size, std::uint32_t value)
{
    std::array<std::uint8_t, sizeof(value)> bytes {};
    const std::uint8_t byteCount = std::min<std::uint8_t>(size, bytes.size());
    for (std::uint8_t i = 0; i < byteCount; ++i)
        bytes[i] = static_cast<std::uint8_t>(value >> (i * 8));
    m_output.write({ bytes.data(), byteCount });
}

} // namespace tinyvmm
