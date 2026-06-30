#pragma once

#include "core/IoDevice.h"

#include <array>
#include <cstdint>
#include <mutex>

namespace tinyvmm {

// The MC146818 CMOS/RTC at ports 0x70 (index) and 0x71 (data). It presents a
// live real-time clock derived from the host wall clock, the standard control
// and status registers, a battery-backed CMOS RAM, and the memory-size
// registers that firmware (OVMF) reads to discover how much RAM is present.
//
// The clock honours Status Register B (BCD/binary data mode and 12/24-hour
// mode) and simulates the update-in-progress (UIP) flag so guests can read a
// coherent time. A guest may set the clock by halting it with the SET bit,
// writing the time and date registers, then clearing SET; the new time is kept
// as an offset from the host clock so it continues to advance afterwards.
class Cmos final : public IoDevice {
public:
    static constexpr std::uint16_t IndexPort = 0x70;
    static constexpr std::uint16_t DataPort = 0x71;

    explicit Cmos(std::uint64_t ramBytes);

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    // Broken-down calendar time used to render and stage the clock registers.
    // year is the full year (e.g. 2026); weekday is 1-7 with Sunday = 1.
    struct DateTime {
        int year { 1970 };
        int month { 1 };
        int day { 1 };
        int weekday { 5 };
        int hour { 0 };
        int minute { 0 };
        int second { 0 };
    };

    enum class Register : std::uint8_t {
        Seconds = 0x00,
        SecondsAlarm = 0x01,
        Minutes = 0x02,
        MinutesAlarm = 0x03,
        Hours = 0x04,
        HoursAlarm = 0x05,
        Weekday = 0x06,
        DayOfMonth = 0x07,
        Month = 0x08,
        Year = 0x09,
        StatusA = 0x0a,
        StatusB = 0x0b,
        StatusC = 0x0c,
        StatusD = 0x0d,
        Century = 0x32,
    };

    void writeWord(std::uint8_t index, std::uint16_t value);

    [[nodiscard]] bool clockHalted() const; // Status B SET bit.
    [[nodiscard]] bool binaryMode() const; // Status B DM bit (1 = binary, 0 = BCD).
    [[nodiscard]] bool twentyFourHour() const; // Status B 24/12 bit.
    [[nodiscard]] bool updateInProgress() const;

    [[nodiscard]] static bool isClockRegister(std::uint8_t index);
    [[nodiscard]] DateTime hostTime() const;

    [[nodiscard]] std::uint8_t encode(int value) const;
    [[nodiscard]] int decode(std::uint8_t value) const;
    [[nodiscard]] std::uint8_t encodeHour(int hour24) const;
    [[nodiscard]] int decodeHour(std::uint8_t value) const;

    [[nodiscard]] std::uint8_t renderClockRegister(Register reg) const;
    void stageClockRegister(Register reg, std::uint8_t value);
    void commitStagedTime();

    [[nodiscard]] std::uint8_t readData() const;
    void writeData(std::uint8_t value);

    std::array<std::uint8_t, 128> m_registers {};
    mutable std::mutex m_mutex;
    std::uint8_t m_index { 0 };
    std::int64_t m_timeOffsetSeconds { 0 }; // guest time = host time + offset.
    DateTime m_staged {}; // edited while the clock is halted via the SET bit.
};

} // namespace tinyvmm
