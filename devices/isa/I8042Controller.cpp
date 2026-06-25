#include "devices/isa/I8042Controller.h"

#include "core/GuestExit.h"

namespace tinyvmm {

std::uint32_t I8042Controller::ioRead(std::uint16_t port, std::uint8_t size)
{
    std::uint32_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint16_t bytePort = static_cast<std::uint16_t>(port + i);
        std::uint8_t byte = 0;
        if (bytePort == 0x61)
            byte = 0x20; // Cloud Hypervisor/kvmtool port-B behavior.
        value |= static_cast<std::uint32_t>(byte) << (i * 8);
    }
    return value;
}

void I8042Controller::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    for (std::uint8_t i = 0; i < size; ++i) {
        const std::uint16_t bytePort = static_cast<std::uint16_t>(port + i);
        const std::uint8_t byte = static_cast<std::uint8_t>(value >> (i * 8));
        if (bytePort == 0x64 && byte == 0xfe)
            throw GuestExitRequested { 0 };
    }
}

} // namespace tinyvmm
