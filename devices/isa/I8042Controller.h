#pragma once

#include "core/IoDevice.h"

#include <cstdint>

namespace tinyvmm {

class I8042Controller final : public IoDevice {
public:
    static constexpr std::uint16_t FirstPort = 0x61;
    static constexpr std::uint16_t LastPort = 0x64;

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;
};

} // namespace tinyvmm
