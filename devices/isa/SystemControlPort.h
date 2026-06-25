#pragma once

#include "core/IoDevice.h"

#include <cstdint>

namespace tinyvmm {

class SystemControlPort final : public IoDevice {
public:
    static constexpr std::uint16_t Port = 0x92;

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    std::uint8_t m_value { 0x02 }; // A20 enabled.
};

} // namespace tinyvmm
