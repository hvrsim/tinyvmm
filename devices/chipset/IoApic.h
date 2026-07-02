#pragma once

#include "core/Device.h"
#include "platform/InterruptController.h"

#include <array>
#include <cstdint>
#include <mutex>

namespace tinyvmm {

class MsiController;

// Minimal 82093AA-compatible I/O APIC. KVM supplies this in-kernel; WHPX does
// not, so this device lets the guest program the MADT-advertised IOAPIC window
// and routes asserted legacy IRQs to the backend's local-APIC injection path.
class IoApic final : public MmioDevice, public LegacyInterruptController {
public:
    static constexpr std::uint32_t PinCount = 24;

    explicit IoApic(MsiController* msi);

    [[nodiscard]] std::uint64_t mmioRead(std::uint64_t offset, std::uint8_t size) override;
    void mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) override;
    void setIrqLine(std::uint8_t irq, bool asserted) override;
    void eoi(std::uint8_t vector);

private:
    struct RedirectionEntry {
        std::uint64_t value { 1ull << 16 }; // Masked until the guest programs it.
        bool lineAsserted { false };
    };

    [[nodiscard]] std::uint32_t readRegister(std::uint8_t index) const;
    void writeRegister(std::uint8_t index, std::uint32_t value);
    void deliver(std::uint8_t irq);
    void maybeDeliverLocked(std::uint8_t irq);

    MsiController* m_msi { nullptr };
    mutable std::mutex m_mutex;
    std::uint8_t m_selectedRegister { 0 };
    std::array<RedirectionEntry, PinCount> m_entries;
};

} // namespace tinyvmm
