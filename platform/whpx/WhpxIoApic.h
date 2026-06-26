#pragma once

#include "core/MmioDevice.h"

#include <array>
#include <cstdint>
#include <mutex>

namespace tinyvmm {

class MsiController;

// A minimal Intel 82093AA I/O APIC. WHPX emulates only the local APIC, so the
// backend models the I/O APIC itself to route legacy ISA interrupt lines. The
// guest programs the redirection table through the IOREGSEL/IOWIN MMIO window at
// 0xFEC00000; asserting a line synthesizes the equivalent MSI message from the
// matching redirection entry and hands it to the MsiController, reusing the same
// delivery path as PCI MSI-X.
class WhpxIoApic final : public MmioDevice {
public:
    static constexpr std::uint64_t BaseAddress = 0xfec00000ull;
    static constexpr std::uint64_t WindowSize = 0x1000;
    static constexpr std::uint8_t RedirectionEntryCount = 24;

    explicit WhpxIoApic(MsiController& msiController);

    [[nodiscard]] std::uint64_t mmioRead(std::uint64_t offset, std::uint8_t size) override;
    void mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) override;

    // Drives an ISA interrupt line. Edge-triggered entries fire on the rising
    // edge; level-triggered entries fire while asserted.
    void setIrqLine(std::uint8_t gsi, bool asserted);

    // Acknowledges an end-of-interrupt from the local APIC so level-triggered
    // entries clear their Remote IRR bit (and re-fire if still asserted).
    void endOfInterrupt(std::uint8_t vector);

private:
    static constexpr std::uint32_t IoRegSelOffset = 0x00;
    static constexpr std::uint32_t IoWinOffset = 0x10;

    static constexpr std::uint32_t IoApicIdRegister = 0x00;
    static constexpr std::uint32_t IoApicVersionRegister = 0x01;
    static constexpr std::uint32_t IoApicArbitrationRegister = 0x02;
    static constexpr std::uint32_t RedirectionTableBase = 0x10;

    [[nodiscard]] std::uint32_t readRegister(std::uint8_t index) const;
    void writeRegister(std::uint8_t index, std::uint32_t value);
    void deliver(std::uint8_t gsi);

    MsiController& m_msiController;
    std::mutex m_mutex;
    std::uint8_t m_ioRegSel { 0 };
    std::uint8_t m_id { 0 };
    std::array<std::uint64_t, RedirectionEntryCount> m_redirectionTable {};
    std::array<bool, RedirectionEntryCount> m_lineAsserted {};
};

} // namespace tinyvmm
