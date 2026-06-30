#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace tinyvmm {

struct SerialPortDefinition {
    std::uint16_t base;
    std::uint8_t irq;
};

inline constexpr std::size_t X86SerialPortCount = 4;
inline constexpr std::array<SerialPortDefinition, X86SerialPortCount> X86SerialPorts {
    SerialPortDefinition { .base = 0x3f8, .irq = 4 },
    SerialPortDefinition { .base = 0x2f8, .irq = 3 },
    SerialPortDefinition { .base = 0x3e8, .irq = 4 },
    SerialPortDefinition { .base = 0x2e8, .irq = 3 },
};
inline constexpr std::array<bool, X86SerialPortCount> DefaultSerialPorts { true, false, false, false };

} // namespace tinyvmm
