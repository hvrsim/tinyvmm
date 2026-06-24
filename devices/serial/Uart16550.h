#pragma once

#include "core/IoDevice.h"
#include "devices/console/ConsoleOutput.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>

namespace tinyvmm {

class LegacyInterruptController;

// NS16550A-compatible UART (COM1 @ 0x3F8). The model implements the programmer
// visible register set, divisor latch, FIFOs, loopback mode, host-backed
// receive data, and interrupt identification state.
class Uart16550 final : public IoDevice {
public:
    static constexpr std::uint16_t Com1Base = 0x3f8;
    static constexpr std::uint16_t PortCount = 8;
    static constexpr std::uint8_t Irq = 4;

    explicit Uart16550(ConsoleOutput& output, LegacyInterruptController* interruptController = nullptr);
    ~Uart16550() override;

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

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

    [[nodiscard]] bool divisorLatchActive() const { return (m_lineControl & 0x80) != 0; }
    [[nodiscard]] bool fifoEnabled() const { return (m_fifoControl & 0x01) != 0; }
    [[nodiscard]] bool loopbackEnabled() const { return (m_modemControl & 0x10) != 0; }

    [[nodiscard]] std::uint8_t readRegister(std::uint16_t offset);
    void writeRegister(std::uint16_t offset, std::uint8_t value);
    [[nodiscard]] std::uint8_t lineStatus();
    [[nodiscard]] std::uint8_t modemStatus() const;
    [[nodiscard]] std::uint8_t interruptIdentification();
    [[nodiscard]] bool hasPendingInterrupt() const;
    void updateInterruptLine();
    void updateModemDelta(std::uint8_t oldStatus, std::uint8_t newStatus);
    void enqueueReceivedByte(std::uint8_t value);
    void clearReceiveFifo();
    void transmit(std::uint8_t value);
    void inputLoop();

    ConsoleOutput& m_output;
    LegacyInterruptController* m_interruptController { nullptr };
    std::deque<std::uint8_t> m_receiveFifo;
    std::mutex m_mutex;
    std::thread m_inputThread;
    std::atomic_bool m_stopInput { false };
    std::uint8_t m_interruptEnable { 0 };
    std::uint8_t m_fifoControl { 0 };
    std::uint8_t m_lineControl { 0x03 }; // 8 data bits, no parity, 1 stop bit.
    std::uint8_t m_modemControl { 0 };
    std::uint8_t m_modemStatusDelta { 0 };
    std::uint8_t m_lineStatusErrors { 0 };
    std::uint8_t m_scratch { 0 };
    std::uint8_t m_divisorLow { 1 };
    std::uint8_t m_divisorHigh { 0 };
    bool m_thrInterruptPending { true };
    bool m_irqAsserted { false };
};

} // namespace tinyvmm
