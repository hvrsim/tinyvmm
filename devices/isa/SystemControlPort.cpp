#include "devices/isa/SystemControlPort.h"

namespace tinyvmm {

std::uint32_t SystemControlPort::ioRead(std::uint16_t, std::uint8_t)
{
    return m_value;
}

void SystemControlPort::ioWrite(std::uint16_t, std::uint8_t, std::uint32_t value)
{
    m_value = static_cast<std::uint8_t>(value) & 0xfe;
}

} // namespace tinyvmm
