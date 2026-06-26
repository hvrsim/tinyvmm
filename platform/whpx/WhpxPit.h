#pragma once

#include "core/IoDevice.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace tinyvmm {

class LegacyInterruptController;

// A minimal Intel 8254 programmable interval timer on the legacy ports
// 0x40-0x43 plus port 0x61's channel-2 gate/output bits. WHPX has no
// in-hypervisor PIT (unlike KVM's KVM_CREATE_PIT2), so the backend emulates one
// to match the KVM feature set:
//   * the guest reads channel 2's down-counter to calibrate the TSC, and
//   * channel 0 drives the periodic timer interrupt (IRQ 0) that advances jiffies.
// A dedicated thread fires channel 0's interrupt through the LegacyInterruptController
// while the guest runs.
class WhpxPit final : public IoDevice {
public:
    static constexpr std::uint16_t BasePort = 0x40;
    static constexpr std::uint16_t LastPort = 0x43;
    static constexpr std::uint16_t SpeakerPort = 0x61;
    static constexpr std::uint8_t IrqLine = 0;

    explicit WhpxPit(LegacyInterruptController& interruptController);
    ~WhpxPit() override;

    WhpxPit(const WhpxPit&) = delete;
    WhpxPit& operator=(const WhpxPit&) = delete;

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

    // Stops the interrupt thread. Idempotent; must be called before the owning
    // backend tears down the partition the interrupt path depends on.
    void stop();

private:
    static constexpr std::uint32_t PitFrequencyHz = 1193182;
    static constexpr std::uint64_t MinPeriodNs = 200000; // Cap channel 0 at 5 kHz.
    static constexpr std::uint16_t ControlPort = 0x43;

    using Clock = std::chrono::steady_clock;

    void writeByte(std::uint16_t port, std::uint8_t byte);
    [[nodiscard]] std::uint8_t readByte(std::uint16_t port);
    void writeControl(std::uint8_t byte);
    void writeData(std::uint8_t channel, std::uint8_t byte);
    [[nodiscard]] std::uint8_t readData(std::uint8_t channel);
    void writeSpeakerControl(std::uint8_t byte);
    [[nodiscard]] std::uint8_t readSpeakerControl() const;
    void latchCount(std::uint8_t channel);
    void loadCounter(std::uint8_t channel);
    [[nodiscard]] std::uint64_t elapsedTicks(std::uint8_t channel) const;
    [[nodiscard]] std::uint16_t currentCount(std::uint8_t channel) const;
    [[nodiscard]] bool outputHigh(std::uint8_t channel) const;

    void armChannel0();
    void timerLoop();
    void raiseChannel0Irq();

    LegacyInterruptController& m_interruptController;

    // Per-channel counter state, touched only by the vCPU thread (guest I/O).
    std::array<std::uint8_t, 3> m_accessMode { { 3, 3, 3 } }; // 1 lo, 2 hi, 3 lo/hi.
    std::array<std::uint8_t, 3> m_operatingMode {};
    std::array<std::uint16_t, 3> m_reload {};
    std::array<std::uint8_t, 3> m_writeState {}; // 0 expecting low byte, 1 high.
    std::array<std::uint8_t, 3> m_readState {}; // 0 next read low byte, 1 high.
    std::array<std::uint16_t, 3> m_readSample {};
    std::array<std::uint16_t, 3> m_latchValue {};
    std::array<bool, 3> m_latchActive {};
    std::array<bool, 3> m_gate { { true, true, false } };
    std::array<Clock::time_point, 3> m_loadTime {};
    std::uint8_t m_speakerControl { 0 };

    // Channel 0 scheduling, shared with the interrupt thread.
    std::mutex m_mutex;
    std::condition_variable m_condition;
    std::thread m_timerThread;
    bool m_stop { false };
    bool m_channel0Active { false };
    bool m_channel0Periodic { false };
    std::uint32_t m_channel0Span { 0 };
    std::uint64_t m_generation { 0 };
};

} // namespace tinyvmm
