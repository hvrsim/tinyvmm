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

} // namespace tinyvmm
