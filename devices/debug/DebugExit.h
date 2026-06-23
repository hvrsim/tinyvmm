#pragma once

#include "core/IoDevice.h"

#include <cstdint>

namespace tinyvmm {

// QEMU-compatible isa-debug-exit device. A guest write requests a clean VM
// shutdown, letting test payloads signal completion without relying on HLT
// semantics (which the in-kernel interrupt controller swallows).
class DebugExit final : public IoDevice {
public:
    static constexpr std::uint16_t Port = 0x501;

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;
};

} // namespace tinyvmm
