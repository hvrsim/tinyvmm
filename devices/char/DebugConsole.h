#pragma once

#include "core/Console.h"
#include "core/IoDevice.h"

#include <cstdint>

namespace tinyvmm {

// Bochs/QEMU-compatible debug output ports. The classic Bochs 0xE9 port exposes
// a presence byte on reads; QEMU's debugcon is write-only. Output-only, so it is
// a write-only Console (it never claims a host input source).
class DebugConsole final : public IoDevice, public Console {
public:
    enum class Mode {
        Bochs,
        QemuDebugcon,
    };

    static constexpr std::uint16_t Port = 0xe9; // Classic Bochs/QEMU console.
    static constexpr std::uint16_t OvmfDebugPort = 0x402; // OVMF debug I/O port.
    static constexpr std::uint32_t PresenceMagic = 0xe9;

    explicit DebugConsole(Mode mode);

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    Mode m_mode;
};

} // namespace tinyvmm
