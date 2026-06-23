#pragma once

#include "core/IoDevice.h"

#include <cstdint>

namespace tinyvmm {

// Bochs/QEMU-compatible debug console. Bytes written to port 0xE9 are forwarded
// to the host's standard output; reads return 0xE9 to advertise the port as
// present, matching the convention used by firmware and early boot code.
class DebugConsole final : public IoDevice {
public:
    static constexpr std::uint16_t Port = 0xe9;

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;
};

} // namespace tinyvmm
