#include "devices/char/Uart16550.h"

#include "platform/LegacyInterruptController.h"

#include <span>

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
    constexpr std::uint8_t FcrDmaMode = 0x08;
    constexpr std::uint8_t FcrTriggerMask = 0xc0;
    constexpr std::uint8_t FcrPersistentMask = FcrFifoEnable | FcrDmaMode | FcrTriggerMask;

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

    constexpr std::size_t HostInputCapacity = 4096;

    [[nodiscard]] std::uint8_t fifoIdentificationBits(bool fifoEnabled)
    {
        return fifoEnabled ? IirFifoBits : 0;
    }

} // namespace

Uart16550::Uart16550(LegacyInterruptController* interruptController, SerialPortDefinition port)
    : Console(true)
    , m_interruptController(interruptController)
    , m_port(port)
{
}

std::uint32_t Uart16550::ioRead(std::uint16_t port, std::uint8_t size)
{
    std::lock_guard lock(m_mutex);
    std::uint32_t value = 0;
    for (std::uint8_t i = 0; i < size; ++i)
        value |= static_cast<std::uint32_t>(readRegister(static_cast<std::uint16_t>(port - m_port.base + i))) << (i * 8);
    return value;
}

void Uart16550::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    std::lock_guard lock(m_mutex);
    for (std::uint8_t i = 0; i < size; ++i)
        writeRegister(static_cast<std::uint16_t>(port - m_port.base + i), static_cast<std::uint8_t>(value >> (i * 8)));
}

std::uint8_t Uart16550::readRegister(std::uint16_t offset)
{
    switch (static_cast<Register>(offset)) {
    case Register::Data: {
        if (divisorLatchActive())
            return m_divisorLow;
        if (m_receiveFifo.empty()) {
            clearInterrupt(Interrupt::ReceivedDataAvailable);
            return 0;
        }

        const std::uint8_t value = m_receiveFifo.front();
        m_receiveFifo.pop_front();
        if (m_receiveFifo.empty())
            clearInterrupt(Interrupt::ReceivedDataAvailable);
        else
            latchInterrupt(Interrupt::ReceivedDataAvailable);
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
        return readLineStatus();
    case Register::ModemStatus: {
        const std::uint8_t value = modemStatus();
        m_modemStatusDelta = 0;
        clearInterrupt(Interrupt::ModemStatus);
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
            const std::uint8_t previousInterruptEnable = m_interruptEnable;
            if ((previousInterruptEnable & IerReceiverLineStatus) == 0)
                clearInterrupt(Interrupt::ReceiverLineStatus);
            if ((previousInterruptEnable & IerReceivedDataAvailable) == 0)
                clearInterrupt(Interrupt::ReceivedDataAvailable);
            if ((previousInterruptEnable & IerTransmitterHoldingEmpty) == 0)
                clearInterrupt(Interrupt::TransmitterHoldingEmpty);
            if ((previousInterruptEnable & IerModemStatus) == 0)
                clearInterrupt(Interrupt::ModemStatus);
            m_interruptEnable = value & IerMask;
            refreshInterrupts();
        }
        break;
    case Register::InterruptIdentification:
        m_fifoControl = value & FcrPersistentMask;
        if (value & FcrClearReceive)
            clearReceiveFifo();
        if (value & FcrClearTransmit)
            clearTransmitFifo();
        if (!(value & FcrFifoEnable))
            clearReceiveFifo();
        break;
    case Register::LineControl:
        m_lineControl = value;
        break;
    case Register::ModemControl: {
        const std::uint8_t oldStatus = modemStatus();
        m_modemControl = value & McrWritableMask;
        updateModemDelta(oldStatus, modemStatus());
        if (m_modemStatusDelta & MsrDeltaMask)
            latchInterrupt(Interrupt::ModemStatus);
        break;
    }
    case Register::Scratch:
        m_scratch = value;
        break;
    default:
        break;
    }
}

bool Uart16550::interruptEnabled(Interrupt interrupt) const
{
    switch (interrupt) {
    case Interrupt::ModemStatus:
        return (m_interruptEnable & IerModemStatus) != 0;
    case Interrupt::TransmitterHoldingEmpty:
        return (m_interruptEnable & IerTransmitterHoldingEmpty) != 0;
    case Interrupt::ReceivedDataAvailable:
        return (m_interruptEnable & IerReceivedDataAvailable) != 0;
    case Interrupt::ReceiverLineStatus:
        return (m_interruptEnable & IerReceiverLineStatus) != 0;
    }
    return false;
}

std::uint8_t Uart16550::readLineStatus()
{
    std::uint8_t status = m_lineStatusErrors;
    if (!m_receiveFifo.empty())
        status |= LsrDataReady;
    if (m_transmitFifo.empty())
        status |= LsrTransmitterHoldingEmpty | LsrTransmitterEmpty;

    m_lineStatusErrors = 0;
    clearInterrupt(Interrupt::ReceiverLineStatus);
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
    const std::uint8_t fifoBits = fifoIdentificationBits(fifoEnabled());

    if (interruptEnabled(Interrupt::ReceiverLineStatus) && m_receiverLineStatusInterrupt)
        return fifoBits | IirReceiverLineStatus;
    if (interruptEnabled(Interrupt::ReceivedDataAvailable) && m_receivedDataAvailableInterrupt)
        return fifoBits | IirReceivedDataAvailable;
    if (interruptEnabled(Interrupt::TransmitterHoldingEmpty) && m_transmitterHoldingEmptyInterrupt) {
        clearInterrupt(Interrupt::TransmitterHoldingEmpty);
        return fifoBits | IirTransmitterHoldingEmpty;
    }
    if (interruptEnabled(Interrupt::ModemStatus) && m_modemStatusInterrupt)
        return fifoBits | IirModemStatus;

    return fifoBits | IirNoInterrupt;
}

void Uart16550::refreshInterrupts()
{
    if (m_lineStatusErrors)
        latchInterrupt(Interrupt::ReceiverLineStatus);
    if (!m_receiveFifo.empty())
        latchInterrupt(Interrupt::ReceivedDataAvailable);
    if (m_modemStatusDelta & MsrDeltaMask)
        latchInterrupt(Interrupt::ModemStatus);
    latchInterrupt(Interrupt::TransmitterHoldingEmpty);
}

void Uart16550::latchInterrupt(Interrupt interrupt)
{
    bool* pending = nullptr;
    switch (interrupt) {
    case Interrupt::ModemStatus:
        pending = &m_modemStatusInterrupt;
        break;
    case Interrupt::TransmitterHoldingEmpty:
        pending = &m_transmitterHoldingEmptyInterrupt;
        break;
    case Interrupt::ReceivedDataAvailable:
        pending = &m_receivedDataAvailableInterrupt;
        break;
    case Interrupt::ReceiverLineStatus:
        pending = &m_receiverLineStatusInterrupt;
        break;
    }

    if (*pending)
        return;

    *pending = true;
    if (interruptEnabled(interrupt))
        triggerInterrupt();
}

void Uart16550::clearInterrupt(Interrupt interrupt)
{
    switch (interrupt) {
    case Interrupt::ModemStatus:
        m_modemStatusInterrupt = false;
        break;
    case Interrupt::TransmitterHoldingEmpty:
        m_transmitterHoldingEmptyInterrupt = false;
        break;
    case Interrupt::ReceivedDataAvailable:
        m_receivedDataAvailableInterrupt = false;
        break;
    case Interrupt::ReceiverLineStatus:
        m_receiverLineStatusInterrupt = false;
        break;
    }
}

void Uart16550::triggerInterrupt()
{
    if (!m_interruptController)
        return;

    m_interruptController->setIrqLine(m_port.irq, true);
    m_interruptController->setIrqLine(m_port.irq, false);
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

std::size_t Uart16550::receiveCapacity() const
{
    return HostInputCapacity;
}

void Uart16550::enqueueReceivedByte(std::uint8_t value)
{
    if (m_receiveFifo.size() >= receiveCapacity()) {
        m_lineStatusErrors |= LsrOverrunError;
        latchInterrupt(Interrupt::ReceiverLineStatus);
        return;
    }

    m_receiveFifo.push_back(value);
    latchInterrupt(Interrupt::ReceivedDataAvailable);
}

void Uart16550::clearReceiveFifo()
{
    m_receiveFifo.clear();
    m_lineStatusErrors = 0;
    clearInterrupt(Interrupt::ReceiverLineStatus);
    clearInterrupt(Interrupt::ReceivedDataAvailable);
}

void Uart16550::clearTransmitFifo()
{
    m_transmitFifo.clear();
    latchInterrupt(Interrupt::TransmitterHoldingEmpty);
}

void Uart16550::transmit(std::uint8_t value)
{
    if (loopbackEnabled()) {
        enqueueReceivedByte(value);
        return;
    }

    m_transmitFifo.push_back(value);
    writeByte(value);
    m_transmitFifo.pop_front();
    latchInterrupt(Interrupt::TransmitterHoldingEmpty);
}

// Host input from the core console loop. Runs on the ConsoleHost thread, so the
// receive FIFO and interrupt line are guarded by m_mutex against the vCPU thread.
void Uart16550::receive(std::span<const std::uint8_t> bytes)
{
    std::lock_guard lock(m_mutex);
    for (std::uint8_t byte : bytes)
        enqueueReceivedByte(byte);
}

} // namespace tinyvmm
