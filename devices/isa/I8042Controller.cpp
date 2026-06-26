#include "devices/isa/I8042Controller.h"

#include "core/GuestExit.h"

namespace tinyvmm {

std::uint32_t I8042Controller::ioRead(std::uint16_t port, std::uint8_t size)
{
    static_cast<void>(port);
    static_cast<void>(size);
    return 0;
}

void I8042Controller::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint16_t bytePort = static_cast<std::uint16_t>(port + i);
        const std::uint8_t byte = static_cast<std::uint8_t>(value >> (i * 8));
        if (bytePort == CommandPort && byte == 0xfe)
            throw GuestExitRequested { 0 };
    }
}

} // namespace tinyvmm
