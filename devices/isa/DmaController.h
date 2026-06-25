#pragma once

#include "core/IoDevice.h"

#include <array>
#include <cstdint>

namespace tinyvmm {

// PC/AT-compatible pair of Intel 8237A DMA controllers. The model implements
// the programmer-visible registers (address/count latches, masks, modes,
// request/status and page registers) so firmware and legacy drivers can probe
// and program DMA state. No ISA bus-mastering device currently consumes DMA
// transfers, so software requests remain pending until the guest clears them.
class DmaController final : public IoDevice {
public:
    static constexpr std::uint16_t FirstControllerFirstPort = 0x00;
    static constexpr std::uint16_t FirstControllerLastPort = 0x0f;
    static constexpr std::uint16_t PageRegisterFirstPort = 0x80;
    static constexpr std::uint16_t PageRegisterLastPort = 0x8f;
    static constexpr std::uint16_t SecondControllerFirstPort = 0xc0;
    static constexpr std::uint16_t SecondControllerLastPort = 0xdf;

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

private:
    struct Channel {
        std::uint16_t baseAddress { 0 };
        std::uint16_t baseCount { 0 };
        std::uint16_t currentAddress { 0 };
        std::uint16_t currentCount { 0 };
        std::uint8_t mode { 0 };
        std::uint8_t page { 0 };
    };

    struct Controller {
        std::array<Channel, 4> channels {};
        std::uint8_t command { 0 };
        std::uint8_t status { 0 };
        std::uint8_t request { 0 };
        std::uint8_t mask { 0x0f };
        bool flipFlopHighByte { false };
    };

    [[nodiscard]] std::uint8_t readByte(std::uint16_t port);
    void writeByte(std::uint16_t port, std::uint8_t value);
    [[nodiscard]] std::uint8_t readChannel(Controller& controller, std::uint8_t registerIndex, std::uint8_t transferShift);
    void writeChannel(Controller& controller, std::uint8_t registerIndex, std::uint8_t transferShift, std::uint8_t value);
    [[nodiscard]] std::uint8_t readControl(Controller& controller, std::uint8_t registerIndex);
    void writeControl(Controller& controller, std::uint8_t registerIndex, std::uint8_t value);
    [[nodiscard]] std::uint8_t readPage(std::uint16_t port) const;
    void writePage(std::uint16_t port, std::uint8_t value);
    void resetController(Controller& controller);

    std::array<Controller, 2> m_controllers;
};

} // namespace tinyvmm
