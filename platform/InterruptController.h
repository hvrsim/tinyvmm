#pragma once

#include <cstdint>

namespace tinyvmm {

// Injects a message-signalled interrupt (MSI/MSI-X) into the guest. A device
// raises an interrupt by handing the controller the exact address/data pair the
// guest programmed into its MSI-X table entry; the backend delivers it to the
// guest's local APIC. Implemented by platform backends (e.g. KVM) and obtained
// through Hypervisor::msiController().
class MsiController {
public:
    virtual ~MsiController() = default;

    virtual void signalMsi(std::uint64_t address, std::uint32_t data) = 0;
};

// Drives legacy ISA interrupt lines through the platform interrupt controller.
// Devices can hold a level-triggered line asserted or pulse an edge-triggered
// line by asserting and then deasserting it.
class LegacyInterruptController {
public:
    virtual ~LegacyInterruptController() = default;

    virtual void setIrqLine(std::uint8_t irq, bool asserted) = 0;
};

} // namespace tinyvmm
