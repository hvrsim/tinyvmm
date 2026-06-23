#include "devices/serial/Uart16550.h"

namespace tinyvmm {

namespace {

// LSR bits: transmitter holding register empty and transmitter empty. Reporting
// both keeps the guest from ever blocking on the UART.
constexpr std::uint8_t LineStatusTransmitterReady = 0x60;
// MSR bits: data carrier detect, data set ready, clear to send.
constexpr std::uint8_t ModemStatusReady = 0xb0;

} // namespace

Uart16550::Uart16550(std::FILE* output)
    : m_output(output)
{
}

std::uint32_t Uart16550::ioRead(std::uint16_t port, std::uint8_t)
{
    switch (port - Com1Base) {
    case Data:
        return divisorLatchActive() ? m_divisorLow : 0;
    case InterruptEnable:
        return divisorLatchActive() ? m_divisorHigh : m_interruptEnable;
    case FifoControl:
        return 0x01; // IIR: no interrupt pending.
    case LineControl:
        return m_lineControl;
    case ModemControl:
        return m_modemControl;
    case LineStatus:
        return LineStatusTransmitterReady;
    case ModemStatus:
        return ModemStatusReady;
    case Scratch:
        return m_scratch;
    }
    return 0xff;
}

void Uart16550::ioWrite(std::uint16_t port, std::uint8_t, std::uint32_t value)
{
    const auto byte = static_cast<std::uint8_t>(value & 0xff);
    switch (port - Com1Base) {
    case Data:
        if (divisorLatchActive()) {
            m_divisorLow = byte;
            break;
        }
        std::putc(byte, m_output);
        std::fflush(m_output);
        break;
    case InterruptEnable:
        if (divisorLatchActive())
            m_divisorHigh = byte;
        else
            m_interruptEnable = byte;
        break;
    case FifoControl:
        break; // FIFO control register: accepted and ignored.
    case LineControl:
        m_lineControl = byte;
        break;
    case ModemControl:
        m_modemControl = byte;
        break;
    case Scratch:
        m_scratch = byte;
        break;
    default:
        break; // LSR and MSR are read-only.
    }
}

} // namespace tinyvmm
