#include "platform/whpx/WhpxPit.h"

#include "core/LegacyInterruptController.h"

namespace tinyvmm {

namespace {

    constexpr std::uint8_t SpeakerGate2 = 0x01;
    constexpr std::uint8_t SpeakerEnable = 0x02;
    constexpr std::uint8_t SpeakerTimer2Output = 0x20;

    std::uint8_t normalizeMode(std::uint8_t mode)
    {
        return mode > 5 ? static_cast<std::uint8_t>(mode - 4) : mode;
    }

} // namespace

WhpxPit::WhpxPit(LegacyInterruptController& interruptController)
    : m_interruptController(interruptController)
{
    m_loadTime.fill(Clock::now());
    m_timerThread = std::thread(&WhpxPit::timerLoop, this);
}

WhpxPit::~WhpxPit()
{
    stop();
}

void WhpxPit::stop()
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stop)
            return;
        m_stop = true;
    }
    m_condition.notify_all();
    if (m_timerThread.joinable())
        m_timerThread.join();
}

std::uint32_t WhpxPit::ioRead(std::uint16_t port, std::uint8_t size)
{
    std::uint32_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i)
        value |= static_cast<std::uint32_t>(readByte(static_cast<std::uint16_t>(port + i))) << (i * 8);
    return value;
}

void WhpxPit::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    for (std::uint8_t i = 0; i < size; ++i)
        writeByte(static_cast<std::uint16_t>(port + i), static_cast<std::uint8_t>(value >> (i * 8)));
}

std::uint8_t WhpxPit::readByte(std::uint16_t port)
{
    if (port == SpeakerPort)
        return readSpeakerControl();

    if (port == ControlPort)
        return 0; // The control word register is write-only.

    const std::uint8_t channel = static_cast<std::uint8_t>(port - BasePort);
    if (channel > 2)
        return 0;
    return readData(channel);
}

void WhpxPit::writeByte(std::uint16_t port, std::uint8_t byte)
{
    if (port == SpeakerPort) {
        writeSpeakerControl(byte);
        return;
    }

    if (port == ControlPort) {
        writeControl(byte);
        return;
    }

    const std::uint8_t channel = static_cast<std::uint8_t>(port - BasePort);
    if (channel > 2)
        return;
    writeData(channel, byte);
}

void WhpxPit::writeControl(std::uint8_t byte)
{
    const std::uint8_t channel = static_cast<std::uint8_t>(byte >> 6);
    if (channel == 3) {
        // Read-back command: latch the counters of the selected channels. The
        // latch-count bit is active low.
        const bool latch = (byte & 0x20) == 0;
        for (std::uint8_t c = 0; c < 3; ++c) {
            if ((byte & (1u << (c + 1))) && latch)
                latchCount(c);
        }
        return;
    }

    const std::uint8_t access = static_cast<std::uint8_t>((byte >> 4) & 0x3);
    if (access == 0) {
        latchCount(channel); // Counter-latch command.
        return;
    }

    m_accessMode[channel] = access;
    m_operatingMode[channel] = normalizeMode(static_cast<std::uint8_t>((byte >> 1) & 0x7));
    m_writeState[channel] = 0;
    m_readState[channel] = 0;
    m_latchActive[channel] = false;
    // The counter is not (re)loaded until a count is written to the data port.
}

void WhpxPit::writeData(std::uint8_t channel, std::uint8_t byte)
{
    switch (m_accessMode[channel]) {
    case 1: // Low byte only.
        m_reload[channel] = static_cast<std::uint16_t>((m_reload[channel] & 0xff00) | byte);
        loadCounter(channel);
        break;
    case 2: // High byte only.
        m_reload[channel] = static_cast<std::uint16_t>((m_reload[channel] & 0x00ff) | (byte << 8));
        loadCounter(channel);
        break;
    case 3: // Low byte then high byte.
        if (m_writeState[channel] == 0) {
            m_reload[channel] = static_cast<std::uint16_t>((m_reload[channel] & 0xff00) | byte);
            m_writeState[channel] = 1;
        } else {
            m_reload[channel] = static_cast<std::uint16_t>((m_reload[channel] & 0x00ff) | (byte << 8));
            m_writeState[channel] = 0;
            loadCounter(channel);
        }
        break;
    default:
        break;
    }
}

std::uint8_t WhpxPit::readData(std::uint8_t channel)
{
    const std::uint16_t value = m_latchActive[channel] ? m_latchValue[channel] : currentCount(channel);

    switch (m_accessMode[channel]) {
    case 1:
        return static_cast<std::uint8_t>(value & 0xff);
    case 2:
        return static_cast<std::uint8_t>((value >> 8) & 0xff);
    case 3:
    default:
        if (m_readState[channel] == 0) {
            m_readSample[channel] = value; // Sample once; report low then high byte.
            m_readState[channel] = 1;
            return static_cast<std::uint8_t>(m_readSample[channel] & 0xff);
        }
        m_readState[channel] = 0;
        m_latchActive[channel] = false;
        return static_cast<std::uint8_t>((m_readSample[channel] >> 8) & 0xff);
    }
}

void WhpxPit::writeSpeakerControl(std::uint8_t byte)
{
    const bool gateWasHigh = m_gate[2];
    const bool gateHigh = (byte & SpeakerGate2) != 0;
    m_speakerControl = byte & (SpeakerGate2 | SpeakerEnable);
    m_gate[2] = gateHigh;

    if (!gateWasHigh && gateHigh)
        m_loadTime[2] = Clock::now();
}

std::uint8_t WhpxPit::readSpeakerControl() const
{
    std::uint8_t value = m_speakerControl;
    if (outputHigh(2))
        value |= SpeakerTimer2Output;
    return value;
}

void WhpxPit::latchCount(std::uint8_t channel)
{
    if (m_latchActive[channel])
        return; // A latched value is already pending.
    m_latchValue[channel] = currentCount(channel);
    m_latchActive[channel] = true;
    m_readState[channel] = 0;
}

void WhpxPit::loadCounter(std::uint8_t channel)
{
    m_loadTime[channel] = Clock::now();
    m_latchActive[channel] = false;
    if (channel == 0)
        armChannel0();
}

std::uint64_t WhpxPit::elapsedTicks(std::uint8_t channel) const
{
    const auto elapsedNs = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - m_loadTime[channel]).count();
    const std::uint64_t ns = elapsedNs > 0 ? static_cast<std::uint64_t>(elapsedNs) : 0;
    return (ns / 1000000000ull) * PitFrequencyHz
        + (ns % 1000000000ull) * PitFrequencyHz / 1000000000ull;
}

// Returns the channel's current down-counter value, derived from the elapsed time
// since it was loaded at the 1.193182 MHz PIT input frequency.
std::uint16_t WhpxPit::currentCount(std::uint8_t channel) const
{
    const std::uint32_t span = m_reload[channel] ? m_reload[channel] : 0x10000;
    if (!m_gate[channel])
        return static_cast<std::uint16_t>(span & 0xffff);

    const std::uint64_t ticks = elapsedTicks(channel);

    switch (m_operatingMode[channel]) {
    case 3:
        return static_cast<std::uint16_t>(span - ((2 * ticks) % span));
    case 2: {
        const std::uint32_t position = static_cast<std::uint32_t>(ticks % span);
        return static_cast<std::uint16_t>((span - position) & 0xffff);
    }
    default:
        return static_cast<std::uint16_t>((span - ticks) & 0xffff);
    }
}

bool WhpxPit::outputHigh(std::uint8_t channel) const
{
    if (!m_gate[channel])
        return false;

    const std::uint32_t span = m_reload[channel] ? m_reload[channel] : 0x10000;
    const std::uint64_t ticks = elapsedTicks(channel);

    switch (m_operatingMode[channel]) {
    case 0:
        return ticks >= span;
    case 2:
        return ticks % span != 0;
    case 3: {
        const std::uint32_t position = static_cast<std::uint32_t>(ticks % span);
        return position < (span + 1) / 2;
    }
    default:
        return true;
    }
}

void WhpxPit::armChannel0()
{
    const bool periodic = m_operatingMode[0] == 2 || m_operatingMode[0] == 3;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_channel0Active = true;
        m_channel0Periodic = periodic;
        m_channel0Span = m_reload[0];
        ++m_generation;
    }
    m_condition.notify_all();
}

void WhpxPit::timerLoop()
{
    std::unique_lock<std::mutex> lock(m_mutex);
    while (!m_stop) {
        if (!m_channel0Active) {
            m_condition.wait(lock);
            continue;
        }

        const std::uint64_t generation = m_generation;
        const std::uint32_t span = m_channel0Span ? m_channel0Span : 0x10000;
        const bool periodic = m_channel0Periodic;

        std::uint64_t periodNs = static_cast<std::uint64_t>(span) * 1000000000ull / PitFrequencyHz;
        if (periodNs < MinPeriodNs)
            periodNs = MinPeriodNs;

        // Sleep for one period, but wake early if reprogrammed or stopped.
        const bool interrupted = m_condition.wait_for(lock, std::chrono::nanoseconds(periodNs),
            [&] { return m_stop || m_generation != generation; });
        if (interrupted)
            continue;

        if (!periodic)
            m_channel0Active = false;

        lock.unlock();
        raiseChannel0Irq();
        lock.lock();
    }
}

void WhpxPit::raiseChannel0Irq()
{
    m_interruptController.setIrqLine(IrqLine, true);
    m_interruptController.setIrqLine(IrqLine, false);
}

} // namespace tinyvmm
