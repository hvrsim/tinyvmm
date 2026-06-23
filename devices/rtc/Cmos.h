#pragma once

#include "core/IoDevice.h"

#include <array>
#include <cstdint>

namespace tinyvmm {

// The MC146818 CMOS/RTC at ports 0x70 (index) and 0x71 (data). It exposes a
// valid real-time clock and the memory-size registers that firmware (OVMF)
// reads to discover how much RAM is present.
class Cmos final : public IoDevice {
public:
    static constexpr std::uint16_t IndexPort = 0x70;
    static constexpr std::uint16_t DataPort = 0x71;

    explicit Cmos(std::uint64_t ramBytes);

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    void writeWord(std::uint8_t index, std::uint16_t value);

    std::array<std::uint8_t, 128> m_registers {};
    std::uint8_t m_index { 0 };
};

} // namespace tinyvmm
