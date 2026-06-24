#pragma once

#include <cstdint>

namespace tinyvmm {

// Injects level-triggered legacy ISA interrupts through the platform interrupt
// controller. Devices assert a line while an interrupt condition is pending and
// deassert it once the guest observes or clears that condition.
class LegacyInterruptController {
public:
    virtual ~LegacyInterruptController() = default;

    virtual void setIrqLine(std::uint8_t irq, bool asserted) = 0;
};

} // namespace tinyvmm
