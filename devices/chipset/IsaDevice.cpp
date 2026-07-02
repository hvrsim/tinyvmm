#include "devices/chipset/IsaDevice.h"

#include "core/Device.h"
#include "core/acpi/AcpiPlatform.h"

#include <algorithm>
#include <chrono>

namespace tinyvmm {

namespace {

    constexpr std::uint64_t OneMiB = 1ull << 20;
    constexpr std::uint64_t SixteenMiB = 16ull << 20;
    constexpr std::uint64_t FourGiB = 1ull << 32;

    constexpr std::uint8_t StatusBSet = 0x80; // Halt the clock to set the time.
    constexpr std::uint8_t StatusB24Hour = 0x02; // 1 = 24-hour, 0 = 12-hour.
    constexpr std::uint8_t StatusBBinary = 0x04; // 1 = binary, 0 = BCD (DM bit).
    constexpr std::uint8_t StatusAUpdateInProgress = 0x80;

    // The MC146818 asserts UIP roughly 244 us before each one-second update so a
    // guest can detect, and read around, the moment the time registers change.
    constexpr std::int64_t UpdateWindowMicros = 244;
    constexpr std::int64_t MicrosPerSecond = 1'000'000;

    constexpr std::uint8_t I8042ResetCommand = 0xfe; // Pulse the CPU reset line.
    constexpr std::uint64_t AcpiPmTimerFrequency = 3'579'545;
    constexpr std::uint16_t LegacyAcpiPmSleepEnable = 1u << 13;

    [[nodiscard]] bool writeTouchesPort(std::uint16_t port, std::uint8_t size, std::uint16_t target)
    {
        return port <= target && target < port + size;
    }

} // namespace

IsaDevice::IsaDevice(std::uint64_t ramBytes)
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

    // Control/status registers: 24-hour BCD clock, oscillator running, valid time.
    m_registers[0x0a] = 0x26; // Status A: oscillator on, ~1.024 kHz rate.
    m_registers[0x0b] = StatusB24Hour; // Status B: 24-hour, BCD, no interrupts.
    m_registers[0x0c] = 0x00; // Status C: no interrupt flags pending.
    m_registers[0x0d] = 0x80; // Status D: RTC has power (valid time).

    m_staged = hostTime();
}

std::uint32_t IsaDevice::ioRead(std::uint16_t port, std::uint8_t size)
{
    switch (port) {
    case RtcDataPort: {
        std::lock_guard lock(m_rtcMutex);
        return rtcRead();
    }
    case RtcIndexPort:
        return 0xff; // The RTC index port is write-only.
    case PicMasterDataPort:
        return m_picMasterMask;
    case PicSlaveDataPort:
        return m_picSlaveMask;
    case PicMasterCommandPort:
    case PicSlaveCommandPort:
        return 0;
    default:
        if (port >= AcpiPmTimerPort && port <= AcpiPmTimerLastPort)
            return readAcpiPmTimer(port, size);
        return 0; // The i8042 command port and debug-exit port read as zero.
    }
}

void IsaDevice::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    if (writeTouchesPort(port, size, AcpiPmSleepControlPort)) {
        const auto offset = static_cast<std::uint8_t>(AcpiPmSleepControlPort - port);
        const auto sleepControl = static_cast<std::uint16_t>(value >> (offset * 8));
        if ((sleepControl & AcpiPmSleepEnable) != 0 || (sleepControl & LegacyAcpiPmSleepEnable) != 0)
            throw GuestExitRequested { 0 };
        return;
    }
    if (writeTouchesPort(port, size, AcpiPmSleepControlPort + 1)) {
        const auto offset = static_cast<std::uint8_t>(AcpiPmSleepControlPort + 1 - port);
        const auto sleepControlHigh = static_cast<std::uint8_t>(value >> (offset * 8));
        if ((sleepControlHigh & (LegacyAcpiPmSleepEnable >> 8)) != 0)
            throw GuestExitRequested { 0 };
        return;
    }

    switch (port) {
    case RtcIndexPort: {
        std::lock_guard lock(m_rtcMutex);
        // The high bit toggles NMI masking; only the register index matters here.
        m_index = static_cast<std::uint8_t>(value & 0x7f);
        return;
    }
    case RtcDataPort: {
        std::lock_guard lock(m_rtcMutex);
        rtcWrite(static_cast<std::uint8_t>(value & 0xff));
        return;
    }
    case PicMasterDataPort:
        m_picMasterMask = static_cast<std::uint8_t>(value);
        return;
    case PicSlaveDataPort:
        m_picSlaveMask = static_cast<std::uint8_t>(value);
        return;
    case PicMasterCommandPort:
    case PicSlaveCommandPort:
        return;
    case DebugExitPort:
        throw GuestExitRequested { value };
    case AcpiPmResetPort:
        if ((value & 0xff) == AcpiPmResetValue)
            throw GuestExitRequested { 0 };
        return;
    case I8042CommandPort:
        // The 0xFE reset pulse requests a clean shutdown; check every byte lane so
        // a wide write to the command port is still honoured.
        for (std::uint8_t i = 0; i < size; ++i) {
            if (static_cast<std::uint16_t>(port + i) == I8042CommandPort
                && static_cast<std::uint8_t>(value >> (i * 8)) == I8042ResetCommand)
                throw GuestExitRequested { 0 };
        }
        return;
    default:
        return;
    }
}

std::uint32_t IsaDevice::readAcpiPmTimer(std::uint16_t port, std::uint8_t size) const
{
    namespace ch = std::chrono;
    const auto elapsed = ch::steady_clock::now() - m_pmTimerStart;
    const auto seconds = ch::duration_cast<ch::seconds>(elapsed);
    const auto nanos = ch::duration_cast<ch::nanoseconds>(elapsed - seconds);
    const std::uint64_t ticks = static_cast<std::uint64_t>(seconds.count()) * AcpiPmTimerFrequency
        + static_cast<std::uint64_t>(nanos.count()) * AcpiPmTimerFrequency / 1'000'000'000ull;
    const std::uint32_t value = static_cast<std::uint32_t>(ticks);
    const std::uint8_t shift = static_cast<std::uint8_t>((port - AcpiPmTimerPort) * 8);
    if (size >= sizeof(std::uint32_t))
        return value >> shift;
    return (value >> shift) & ((1u << (size * 8)) - 1u);
}

void IsaDevice::writeWord(std::uint8_t index, std::uint16_t value)
{
    m_registers[index] = static_cast<std::uint8_t>(value & 0xff);
    m_registers[index + 1] = static_cast<std::uint8_t>(value >> 8);
}

bool IsaDevice::clockHalted() const
{
    return (m_registers[0x0b] & StatusBSet) != 0;
}

bool IsaDevice::binaryMode() const
{
    return (m_registers[0x0b] & StatusBBinary) != 0;
}

bool IsaDevice::twentyFourHour() const
{
    return (m_registers[0x0b] & StatusB24Hour) != 0;
}

bool IsaDevice::updateInProgress() const
{
    if (clockHalted())
        return false;

    namespace ch = std::chrono;
    const auto now = ch::system_clock::now() + ch::seconds { m_timeOffsetSeconds };
    const auto withinSecond = now - ch::floor<ch::seconds>(now);
    const std::int64_t micros = ch::duration_cast<ch::microseconds>(withinSecond).count();
    return micros >= MicrosPerSecond - UpdateWindowMicros;
}

bool IsaDevice::isClockRegister(std::uint8_t index)
{
    switch (index) {
    case 0x00: // Seconds.
    case 0x02: // Minutes.
    case 0x04: // Hours.
    case 0x06: // Weekday.
    case 0x07: // Day of month.
    case 0x08: // Month.
    case 0x09: // Year.
    case 0x32: // Century.
        return true;
    default:
        return false;
    }
}

IsaDevice::DateTime IsaDevice::hostTime() const
{
    namespace ch = std::chrono;
    const auto now = ch::system_clock::now() + ch::seconds { m_timeOffsetSeconds };
    const auto seconds = ch::floor<ch::seconds>(now);
    const auto days = ch::floor<ch::days>(seconds);
    const ch::year_month_day date { days };
    const ch::hh_mm_ss<ch::seconds> time { seconds - days };
    const ch::weekday weekday { days };

    DateTime result;
    result.year = static_cast<int>(date.year());
    result.month = static_cast<int>(static_cast<unsigned>(date.month()));
    result.day = static_cast<int>(static_cast<unsigned>(date.day()));
    result.weekday = static_cast<int>(weekday.c_encoding()) + 1; // chrono: 0 = Sunday.
    result.hour = static_cast<int>(time.hours().count());
    result.minute = static_cast<int>(time.minutes().count());
    result.second = static_cast<int>(time.seconds().count());
    return result;
}

std::uint8_t IsaDevice::encode(int value) const
{
    if (binaryMode())
        return static_cast<std::uint8_t>(value);
    return static_cast<std::uint8_t>(((value / 10) << 4) | (value % 10));
}

int IsaDevice::decode(std::uint8_t value) const
{
    if (binaryMode())
        return value;
    return ((value >> 4) * 10) + (value & 0x0f);
}

std::uint8_t IsaDevice::encodeHour(int hour24) const
{
    if (twentyFourHour())
        return encode(hour24);

    const bool pm = hour24 >= 12;
    int hour12 = hour24 % 12;
    if (hour12 == 0)
        hour12 = 12;

    std::uint8_t encoded = encode(hour12);
    if (pm)
        encoded |= 0x80; // 12-hour mode carries PM in the high bit.
    return encoded;
}

int IsaDevice::decodeHour(std::uint8_t value) const
{
    if (twentyFourHour())
        return decode(value & 0x7f);

    const bool pm = (value & 0x80) != 0;
    const int hour12 = decode(value & 0x7f);
    int hour24 = hour12 % 12;
    if (pm)
        hour24 += 12;
    return hour24;
}

std::uint8_t IsaDevice::renderClockRegister(Register reg) const
{
    const DateTime time = clockHalted() ? m_staged : hostTime();
    switch (reg) {
    case Register::Seconds:
        return encode(time.second);
    case Register::Minutes:
        return encode(time.minute);
    case Register::Hours:
        return encodeHour(time.hour);
    case Register::Weekday:
        return encode(time.weekday);
    case Register::DayOfMonth:
        return encode(time.day);
    case Register::Month:
        return encode(time.month);
    case Register::Year:
        return encode(time.year % 100);
    case Register::Century:
        return encode(time.year / 100);
    default:
        return 0;
    }
}

void IsaDevice::stageClockRegister(Register reg, std::uint8_t value)
{
    switch (reg) {
    case Register::Seconds:
        m_staged.second = decode(value);
        break;
    case Register::Minutes:
        m_staged.minute = decode(value);
        break;
    case Register::Hours:
        m_staged.hour = decodeHour(value);
        break;
    case Register::Weekday:
        m_staged.weekday = decode(value);
        break;
    case Register::DayOfMonth:
        m_staged.day = decode(value);
        break;
    case Register::Month:
        m_staged.month = decode(value);
        break;
    case Register::Year:
        m_staged.year = (m_staged.year / 100) * 100 + decode(value);
        break;
    case Register::Century:
        m_staged.year = decode(value) * 100 + (m_staged.year % 100);
        break;
    default:
        break;
    }
}

void IsaDevice::commitStagedTime()
{
    namespace ch = std::chrono;
    const int month = std::clamp(m_staged.month, 1, 12);
    const int day = std::clamp(m_staged.day, 1, 31);
    const int hour = std::clamp(m_staged.hour, 0, 23);
    const int minute = std::clamp(m_staged.minute, 0, 59);
    const int second = std::clamp(m_staged.second, 0, 59);

    const ch::year_month_day date {
        ch::year { m_staged.year },
        ch::month { static_cast<unsigned>(month) },
        ch::day { static_cast<unsigned>(day) },
    };
    const ch::sys_seconds guest = ch::sys_days { date }
        + ch::hours { hour } + ch::minutes { minute } + ch::seconds { second };
    const auto host = ch::floor<ch::seconds>(ch::system_clock::now());
    m_timeOffsetSeconds = (guest - host).count();
}

std::uint8_t IsaDevice::rtcRead() const
{
    if (isClockRegister(m_index))
        return renderClockRegister(static_cast<Register>(m_index));

    switch (static_cast<Register>(m_index)) {
    case Register::StatusA:
        return static_cast<std::uint8_t>((m_registers[0x0a] & 0x7f)
            | (updateInProgress() ? StatusAUpdateInProgress : 0x00));
    case Register::StatusC:
        // Reading Status C clears its interrupt flags; tinyvmm never raises an RTC
        // interrupt, so no flags are ever set.
        return 0x00;
    default:
        return m_registers[m_index & 0x7f];
    }
}

void IsaDevice::rtcWrite(std::uint8_t value)
{
    if (isClockRegister(m_index)) {
        const Register reg = static_cast<Register>(m_index);
        const bool halted = clockHalted();
        if (!halted)
            m_staged = hostTime(); // Edit a snapshot so other fields are preserved.
        stageClockRegister(reg, value);
        if (!halted)
            commitStagedTime();
        return;
    }

    switch (static_cast<Register>(m_index)) {
    case Register::StatusA:
        m_registers[0x0a] = value & 0x7f; // UIP (bit 7) is read-only.
        break;
    case Register::StatusB: {
        const bool wasHalted = clockHalted();
        m_registers[0x0b] = value;
        const bool nowHalted = clockHalted();
        if (!wasHalted && nowHalted)
            m_staged = hostTime(); // Begin editing from the current time.
        else if (wasHalted && !nowHalted)
            commitStagedTime(); // Apply the time written while halted.
        break;
    }
    case Register::StatusC:
    case Register::StatusD:
        break; // Status C and D are read-only.
    default:
        m_registers[m_index & 0x7f] = value; // Battery-backed CMOS RAM.
        break;
    }
}

} // namespace tinyvmm
