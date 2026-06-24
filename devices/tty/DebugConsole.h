#pragma once

#include "core/IoDevice.h"
#include "devices/console/ConsoleOutput.h"

#include <cstdint>

namespace tinyvmm {

// Bochs/QEMU-compatible debug output ports. The classic Bochs 0xE9 port exposes
// a presence byte on reads; QEMU's debugcon is write-only.
class DebugConsole final : public IoDevice {
public:
    enum class Mode {
        Bochs,
        QemuDebugcon,
    };

    static constexpr std::uint16_t Port = 0xe9; // Classic Bochs/QEMU console.
    static constexpr std::uint16_t OvmfDebugPort = 0x402; // OVMF debug I/O port.
    static constexpr std::uint32_t PresenceMagic = 0xe9;

    explicit DebugConsole(ConsoleOutput& output, Mode mode);

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    ConsoleOutput& m_output;
    Mode m_mode;
};

} // namespace tinyvmm
