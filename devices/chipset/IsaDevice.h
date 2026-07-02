#pragma once

#include "core/Device.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <mutex>

namespace tinyvmm {

// The legacy platform chipset: the fixed-function I/O a PC southbridge exposes on
// the ISA/LPC bus, gathered into one device so the device model stays small. It
// provides four otherwise-trivial functions on their standard ports:
//
//   - MC146818 CMOS/RTC (0x70 index, 0x71 data): a live real-time clock derived
//     from the host wall clock, the control/status registers, battery-backed CMOS
//     RAM, and the memory-size registers firmware (OVMF) reads to size RAM. The
//     clock honours Status Register B (BCD/binary and 12/24-hour mode) and the
//     update-in-progress flag; a guest sets it by halting the clock with the SET
//     bit, writing the time registers, then clearing SET (kept as an offset from
//     the host clock so it keeps advancing).
//   - i8042 keyboard-controller command port (0x64): the 0xFE pulse a guest uses
//     to reset the machine requests a clean VM shutdown.
//   - QEMU isa-debug-exit port (0x501): a guest write requests shutdown, letting
//     test payloads signal completion without relying on HLT.
//   - the hardware-reduced ACPI sleep-control/status and reset registers the FADT
//     advertises: entering S5 (soft-off) or writing the reset value requests a
//     clean VM shutdown, just like a real machine powering off.
class IsaDevice final : public IoDevice {
public:
    static constexpr std::uint16_t RtcIndexPort = 0x70;
    static constexpr std::uint16_t RtcDataPort = 0x71;
    static constexpr std::uint16_t I8042CommandPort = 0x64;
    static constexpr std::uint16_t DebugExitPort = 0x501;
    static constexpr std::uint16_t PicMasterCommandPort = 0x20;
    static constexpr std::uint16_t PicMasterDataPort = 0x21;
    static constexpr std::uint16_t PicSlaveCommandPort = 0xa0;
    static constexpr std::uint16_t PicSlaveDataPort = 0xa1;

    explicit IsaDevice(std::uint64_t ramBytes);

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

    [[nodiscard]] std::uint8_t rtcRead() const;
    void rtcWrite(std::uint8_t value);
    [[nodiscard]] std::uint32_t readAcpiPmTimer(std::uint16_t port, std::uint8_t size) const;

    std::array<std::uint8_t, 128> m_registers {};
    mutable std::mutex m_rtcMutex;
    std::chrono::steady_clock::time_point m_pmTimerStart { std::chrono::steady_clock::now() };
    std::uint8_t m_index { 0 };
    std::uint8_t m_picMasterMask { 0xff };
    std::uint8_t m_picSlaveMask { 0xff };
    std::int64_t m_timeOffsetSeconds { 0 }; // guest time = host time + offset.
    DateTime m_staged {}; // edited while the clock is halted via the SET bit.
};

} // namespace tinyvmm
