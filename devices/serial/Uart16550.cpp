#include "devices/serial/Uart16550.h"

#include "core/LegacyInterruptController.h"
#include "core/Logging.h"

#include <algorithm>
#include <chrono>
#include <exception>

namespace tinyvmm {

namespace {

    constexpr std::uint8_t IerReceivedDataAvailable = 0x01;
    constexpr std::uint8_t IerTransmitterHoldingEmpty = 0x02;
    constexpr std::uint8_t IerReceiverLineStatus = 0x04;
    constexpr std::uint8_t IerModemStatus = 0x08;
    constexpr std::uint8_t IerMask = 0x0f;

    constexpr std::uint8_t IirModemStatus = 0x00;
    constexpr std::uint8_t IirNoInterrupt = 0x01;
    constexpr std::uint8_t IirTransmitterHoldingEmpty = 0x02;
    constexpr std::uint8_t IirReceivedDataAvailable = 0x04;
    constexpr std::uint8_t IirReceiverLineStatus = 0x06;
    constexpr std::uint8_t IirFifoBits = 0xc0;

    constexpr std::uint8_t FcrFifoEnable = 0x01;
    constexpr std::uint8_t FcrClearReceive = 0x02;
    constexpr std::uint8_t FcrClearTransmit = 0x04;
    constexpr std::uint8_t FcrWritableMask = 0xc9;

    constexpr std::uint8_t McrDataTerminalReady = 0x01;
    constexpr std::uint8_t McrRequestToSend = 0x02;
    constexpr std::uint8_t McrOut1 = 0x04;
    constexpr std::uint8_t McrOut2 = 0x08;
    constexpr std::uint8_t McrLoopback = 0x10;
    constexpr std::uint8_t McrWritableMask = 0x1f;

    constexpr std::uint8_t LsrDataReady = 0x01;
    constexpr std::uint8_t LsrOverrunError = 0x02;
    constexpr std::uint8_t LsrTransmitterHoldingEmpty = 0x20;
    constexpr std::uint8_t LsrTransmitterEmpty = 0x40;

    constexpr std::uint8_t MsrDeltaClearToSend = 0x01;
    constexpr std::uint8_t MsrDeltaDataSetReady = 0x02;
    constexpr std::uint8_t MsrTrailingEdgeRing = 0x04;
    constexpr std::uint8_t MsrDeltaCarrierDetect = 0x08;
    constexpr std::uint8_t MsrClearToSend = 0x10;
    constexpr std::uint8_t MsrDataSetReady = 0x20;
    constexpr std::uint8_t MsrRingIndicator = 0x40;
    constexpr std::uint8_t MsrCarrierDetect = 0x80;
    constexpr std::uint8_t MsrDefaultReady = MsrClearToSend | MsrDataSetReady | MsrCarrierDetect;
    constexpr std::uint8_t MsrDeltaMask = 0x0f;

    constexpr std::size_t FifoCapacity = 16;
    constexpr std::size_t InputBufferSize = 64;
    constexpr std::chrono::milliseconds InputPollInterval { 10 };

    [[nodiscard]] std::uint8_t fifoCapacity(bool fifoEnabled)
    {
        return fifoEnabled ? FifoCapacity : 1;
    }

} // namespace

Uart16550::Uart16550(ConsoleOutput& output, LegacyInterruptController* interruptController)
    : m_output(output)
    , m_interruptController(interruptController)
{
    if (m_output.readable())
        m_inputThread = std::thread(&Uart16550::inputLoop, this);
}

Uart16550::~Uart16550()
{
    m_stopInput = true;
    if (m_inputThread.joinable())
        m_inputThread.join();
    if (m_irqAsserted && m_interruptController) {
        try {
            m_interruptController->setIrqLine(Irq, false);
        } catch (const std::exception& error) {
            logWarning("failed to deassert serial IRQ: {}", error.what());
        }
    }
}

std::uint32_t Uart16550::ioRead(std::uint16_t port, std::uint8_t size)
{
    std::lock_guard lock(m_mutex);
    std::uint32_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i)
        value |= static_cast<std::uint32_t>(readRegister(static_cast<std::uint16_t>(port - Com1Base + i))) << (i * 8);
    return value;
}

void Uart16550::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    std::lock_guard lock(m_mutex);
    for (std::uint8_t i = 0; i < size; ++i)
        writeRegister(static_cast<std::uint16_t>(port - Com1Base + i), static_cast<std::uint8_t>(value >> (i * 8)));
}

std::uint8_t Uart16550::readRegister(std::uint16_t offset)
{
    switch (static_cast<Register>(offset)) {
    case Register::Data: {
        if (divisorLatchActive())
            return m_divisorLow;
        if (m_receiveFifo.empty())
            return 0;
        const std::uint8_t value = m_receiveFifo.front();
        m_receiveFifo.pop_front();
        updateInterruptLine();
        return value;
    }
    case Register::InterruptEnable:
        return divisorLatchActive() ? m_divisorHigh : m_interruptEnable;
    case Register::InterruptIdentification:
        return interruptIdentification();
    case Register::LineControl:
        return m_lineControl;
    case Register::ModemControl:
        return m_modemControl;
    case Register::LineStatus:
        return lineStatus();
    case Register::ModemStatus: {
        const std::uint8_t value = modemStatus();
        m_modemStatusDelta = 0;
        updateInterruptLine();
        return value;
    }
    case Register::Scratch:
        return m_scratch;
    default:
        return 0xff;
    }
}

void Uart16550::writeRegister(std::uint16_t offset, std::uint8_t value)
{
    switch (static_cast<Register>(offset)) {
    case Register::Data:
        if (divisorLatchActive())
            m_divisorLow = value;
        else
            transmit(value);
        break;
    case Register::InterruptEnable:
        if (divisorLatchActive())
            m_divisorHigh = value;
        else {
            m_interruptEnable = value & IerMask;
            if (m_interruptEnable & IerTransmitterHoldingEmpty)
                m_thrInterruptPending = true;
        }
        updateInterruptLine();
        break;
    case Register::InterruptIdentification:
        m_fifoControl = value & FcrWritableMask;
        if (value & FcrClearReceive)
            clearReceiveFifo();
        if (value & FcrClearTransmit)
            m_thrInterruptPending = true;
        if (!(value & FcrFifoEnable))
            clearReceiveFifo();
        updateInterruptLine();
        break;
    case Register::LineControl:
        m_lineControl = value;
        break;
    case Register::ModemControl: {
        const std::uint8_t oldStatus = modemStatus();
        m_modemControl = value & McrWritableMask;
        updateModemDelta(oldStatus, modemStatus());
        updateInterruptLine();
        break;
    }
    case Register::Scratch:
        m_scratch = value;
        break;
    default:
        break;
    }
}

std::uint8_t Uart16550::lineStatus()
{
    std::uint8_t status = LsrTransmitterHoldingEmpty | LsrTransmitterEmpty | m_lineStatusErrors;
    if (!m_receiveFifo.empty())
        status |= LsrDataReady;
    m_lineStatusErrors = 0;
    updateInterruptLine();
    return status;
}

std::uint8_t Uart16550::modemStatus() const
{
    if (!loopbackEnabled())
        return MsrDefaultReady | m_modemStatusDelta;

    std::uint8_t status = m_modemStatusDelta;
    if (m_modemControl & McrRequestToSend)
        status |= MsrClearToSend;
    if (m_modemControl & McrDataTerminalReady)
        status |= MsrDataSetReady;
    if (m_modemControl & McrOut1)
        status |= MsrRingIndicator;
    if (m_modemControl & McrOut2)
        status |= MsrCarrierDetect;
    return status;
}

std::uint8_t Uart16550::interruptIdentification()
{
    const std::uint8_t fifoBits = fifoEnabled() ? IirFifoBits : 0;

    if ((m_interruptEnable & IerReceiverLineStatus) && m_lineStatusErrors)
        return fifoBits | IirReceiverLineStatus;
    if ((m_interruptEnable & IerReceivedDataAvailable) && !m_receiveFifo.empty())
        return fifoBits | IirReceivedDataAvailable;
    if ((m_interruptEnable & IerTransmitterHoldingEmpty) && m_thrInterruptPending) {
        m_thrInterruptPending = false;
        updateInterruptLine();
        return fifoBits | IirTransmitterHoldingEmpty;
    }
    if ((m_interruptEnable & IerModemStatus) && (m_modemStatusDelta & MsrDeltaMask))
        return fifoBits | IirModemStatus;

    return fifoBits | IirNoInterrupt;
}

bool Uart16550::hasPendingInterrupt() const
{
    if ((m_interruptEnable & IerReceiverLineStatus) && m_lineStatusErrors)
        return true;
    if ((m_interruptEnable & IerReceivedDataAvailable) && !m_receiveFifo.empty())
        return true;
    if ((m_interruptEnable & IerTransmitterHoldingEmpty) && m_thrInterruptPending)
        return true;
    if ((m_interruptEnable & IerModemStatus) && (m_modemStatusDelta & MsrDeltaMask))
        return true;
    return false;
}

void Uart16550::updateInterruptLine()
{
    if (!m_interruptController)
        return;

    const bool asserted = hasPendingInterrupt();
    if (asserted == m_irqAsserted)
        return;
    m_interruptController->setIrqLine(Irq, asserted);
    m_irqAsserted = asserted;
}

void Uart16550::updateModemDelta(std::uint8_t oldStatus, std::uint8_t newStatus)
{
    const std::uint8_t changed = static_cast<std::uint8_t>((oldStatus ^ newStatus) >> 4);
    if (changed & 0x1)
        m_modemStatusDelta |= MsrDeltaClearToSend;
    if (changed & 0x2)
        m_modemStatusDelta |= MsrDeltaDataSetReady;
    if ((oldStatus & MsrRingIndicator) && !(newStatus & MsrRingIndicator))
        m_modemStatusDelta |= MsrTrailingEdgeRing;
    if (changed & 0x8)
        m_modemStatusDelta |= MsrDeltaCarrierDetect;
}

void Uart16550::enqueueReceivedByte(std::uint8_t value)
{
    if (m_receiveFifo.size() >= fifoCapacity(fifoEnabled())) {
        m_lineStatusErrors |= LsrOverrunError;
        updateInterruptLine();
        return;
    }
    m_receiveFifo.push_back(value);
    updateInterruptLine();
}

void Uart16550::clearReceiveFifo()
{
    m_receiveFifo.clear();
    m_lineStatusErrors = 0;
    updateInterruptLine();
}

void Uart16550::transmit(std::uint8_t value)
{
    m_thrInterruptPending = true;
    if (loopbackEnabled()) {
        enqueueReceivedByte(value);
        return;
    }
    m_output.writeByte(value);
    updateInterruptLine();
}

void Uart16550::inputLoop()
{
    std::array<std::uint8_t, InputBufferSize> buffer {};
    while (!m_stopInput) {
        std::size_t bytesRead = 0;
        try {
            bytesRead = m_output.read(buffer);
        } catch (const std::exception& error) {
            logWarning("serial console input disabled: {}", error.what());
            return;
        }

        if (bytesRead == 0) {
            std::this_thread::sleep_for(InputPollInterval);
            continue;
        }

        std::lock_guard lock(m_mutex);
        for (std::uint8_t byte : std::span(buffer).first(bytesRead))
            enqueueReceivedByte(byte);
    }
}

} // namespace tinyvmm
