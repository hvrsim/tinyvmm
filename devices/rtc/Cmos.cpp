#include "devices/rtc/Cmos.h"

#include <algorithm>

namespace tinyvmm {

namespace {
    constexpr std::uint64_t OneMiB = 1ull << 20;
    constexpr std::uint64_t SixteenMiB = 16ull << 20;
    constexpr std::uint64_t FourGiB = 1ull << 32;
} // namespace

Cmos::Cmos(std::uint64_t ramBytes)
{
    const std::uint64_t below4g = std::min<std::uint64_t>(ramBytes, FourGiB);

    // Base memory: 640 KiB.
    writeWord(0x15, 640);

    // Extended memory above 1 MiB, in KiB, saturated at 0xFFFF (i.e. 64 MiB).
    std::uint64_t extendedKib = below4g > OneMiB ? (below4g - OneMiB) / 1024 : 0;
    extendedKib = std::min<std::uint64_t>(extendedKib, 0xffff);
    writeWord(0x17, static_cast<std::uint16_t>(extendedKib));
    writeWord(0x30, static_cast<std::uint16_t>(extendedKib));

    // Memory from 16 MiB up to 4 GiB, in 64 KiB units. This is OVMF's primary
    // source for the size of RAM below 4 GiB.
    const std::uint64_t above16m = below4g > SixteenMiB ? (below4g - SixteenMiB) >> 16 : 0;
    writeWord(0x34, static_cast<std::uint16_t>(above16m));

    // No memory above 4 GiB (registers 0x5B-0x5D stay zero).

    // Minimal valid RTC state: 24-hour BCD clock, update done, battery good.
    m_registers[0x0a] = 0x26; // Status A: oscillator on, ~1 kHz rate.
    m_registers[0x0b] = 0x02; // Status B: 24-hour, BCD.
    m_registers[0x0c] = 0x00; // Status C: no interrupts pending.
    m_registers[0x0d] = 0x80; // Status D: RTC has power (valid time).
}

void Cmos::writeWord(std::uint8_t index, std::uint16_t value)
{
    m_registers[index] = static_cast<std::uint8_t>(value & 0xff);
    m_registers[index + 1] = static_cast<std::uint8_t>(value >> 8);
}

std::uint32_t Cmos::ioRead(std::uint16_t port, std::uint8_t)
{
    if (port == DataPort)
        return m_registers[m_index & 0x7f];
    return 0xff;
}

void Cmos::ioWrite(std::uint16_t port, std::uint8_t, std::uint32_t value)
{
    if (port == IndexPort) {
        // The high bit toggles NMI masking; only the register index matters here.
        m_index = static_cast<std::uint8_t>(value & 0x7f);
        return;
    }
    if (port == DataPort)
        m_registers[m_index & 0x7f] = static_cast<std::uint8_t>(value & 0xff);
}

} // namespace tinyvmm
