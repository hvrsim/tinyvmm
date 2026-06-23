#pragma once

#include "core/IoDevice.h"

#include <cstdint>
#include <cstdio>

namespace tinyvmm {

// Bochs/QEMU-compatible debug console. Bytes written are forwarded to a host
// stream; reads return the 0xE9 presence magic. Used both as the classic 0xE9
// console and as OVMF's 0x402 debug I/O port.
class DebugConsole final : public IoDevice {
public:
    static constexpr std::uint16_t Port = 0xe9; // Classic Bochs/QEMU console.
    static constexpr std::uint16_t OvmfDebugPort = 0x402; // OVMF debug I/O port.
    static constexpr std::uint32_t PresenceMagic = 0xe9;

    explicit DebugConsole(std::FILE* output = stdout);

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    std::FILE* m_output;
};

} // namespace tinyvmm
