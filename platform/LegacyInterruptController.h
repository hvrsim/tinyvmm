#pragma once

#include <cstdint>

namespace tinyvmm {

// Drives legacy ISA interrupt lines through the platform interrupt controller.
// Devices can hold a level-triggered line asserted or pulse an edge-triggered
// line by asserting and then deasserting it.
class LegacyInterruptController {
public:
    virtual ~LegacyInterruptController() = default;

    virtual void setIrqLine(std::uint8_t irq, bool asserted) = 0;
};

} // namespace tinyvmm
