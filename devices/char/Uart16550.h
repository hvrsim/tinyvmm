#pragma once

#include "core/Device.h"
#include "core/SerialPort.h"
#include "platform/Console.h"

#include <cstdint>
#include <deque>
#include <mutex>
#include <span>

namespace tinyvmm {

class LegacyInterruptController;

// NS16550A-compatible UART. The model mirrors the small UART implementations
// used by Firecracker/vm-superio and cloud-hypervisor: register state is latched
// in the device, guest output is consumed immediately, and each newly-visible
// interrupt cause pulses the configured legacy IRQ line.
class Uart16550 final : public IoDevice, public Console {
public:
    static constexpr std::uint16_t PortCount = 8;

    explicit Uart16550(LegacyInterruptController* interruptController = nullptr, SerialPortDefinition port = X86SerialPorts[0]);
    ~Uart16550() override = default;

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

protected:
    void receive(std::span<const std::uint8_t> bytes) override;

private:
    enum class Register : std::uint16_t {
        Data = 0, // RBR/THR, or divisor latch low when DLAB is set.
        InterruptEnable = 1, // IER, or divisor latch high when DLAB is set.
        InterruptIdentification = 2, // IIR on read, FCR on write.
        LineControl = 3, // LCR (bit 7 is DLAB).
        ModemControl = 4, // MCR.
        LineStatus = 5, // LSR.
        ModemStatus = 6, // MSR.
        Scratch = 7,
    };

    enum class Interrupt {
        ModemStatus,
        TransmitterHoldingEmpty,
        ReceivedDataAvailable,
        ReceiverLineStatus,
    };

    [[nodiscard]] bool divisorLatchActive() const { return (m_lineControl & 0x80) != 0; }
    [[nodiscard]] bool fifoEnabled() const { return (m_fifoControl & 0x01) != 0; }
    [[nodiscard]] bool loopbackEnabled() const { return (m_modemControl & 0x10) != 0; }
    [[nodiscard]] bool interruptEnabled(Interrupt interrupt) const;

    [[nodiscard]] std::uint8_t readRegister(std::uint16_t offset);
    void writeRegister(std::uint16_t offset, std::uint8_t value);
    [[nodiscard]] std::uint8_t readLineStatus();
    [[nodiscard]] std::uint8_t modemStatus() const;
    [[nodiscard]] std::uint8_t interruptIdentification();
    void refreshInterrupts();
    void latchInterrupt(Interrupt interrupt);
    void clearInterrupt(Interrupt interrupt);
    void triggerInterrupt();
    void updateModemDelta(std::uint8_t oldStatus, std::uint8_t newStatus);
    [[nodiscard]] std::size_t receiveCapacity() const;
    void enqueueReceivedByte(std::uint8_t value);
    void clearReceiveFifo();
    void clearTransmitFifo();
    void transmit(std::uint8_t value);

    LegacyInterruptController* m_interruptController { nullptr };
    SerialPortDefinition m_port { X86SerialPorts[0] };
    std::deque<std::uint8_t> m_receiveFifo;
    std::deque<std::uint8_t> m_transmitFifo;
    std::mutex m_mutex;
    std::uint8_t m_interruptEnable { 0 };
    std::uint8_t m_fifoControl { 0 };
    std::uint8_t m_lineControl { 0x03 }; // 8 data bits, no parity, 1 stop bit.
    std::uint8_t m_modemControl { 0x08 };
    std::uint8_t m_modemStatusDelta { 0 };
    std::uint8_t m_lineStatusErrors { 0 };
    std::uint8_t m_scratch { 0 };
    std::uint8_t m_divisorLow { 12 };
    std::uint8_t m_divisorHigh { 0 };
    bool m_receiverLineStatusInterrupt { false };
    bool m_receivedDataAvailableInterrupt { false };
    bool m_transmitterHoldingEmptyInterrupt { false };
    bool m_modemStatusInterrupt { false };
};

} // namespace tinyvmm
