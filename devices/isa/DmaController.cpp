#include "devices/isa/DmaController.h"

#include <algorithm>

namespace tinyvmm {

namespace {

    constexpr std::uint8_t ControllerChannelCount = 4;
    constexpr std::uint8_t ControllerMask = 0x0f;
    constexpr std::uint8_t RequestBit = 0x04;

    [[nodiscard]] std::uint8_t pageRegisterChannel(std::uint16_t port)
    {
        switch (port) {
        case 0x87:
            return 0;
        case 0x83:
            return 1;
        case 0x81:
            return 2;
        case 0x82:
            return 3;
        case 0x8f:
            return 4;
        case 0x8b:
            return 5;
        case 0x89:
            return 6;
        case 0x8a:
            return 7;
        default:
            return 0xff;
        }
    }

} // namespace

std::uint32_t DmaController::ioRead(std::uint16_t port, std::uint8_t size)
{
    static_cast<void>(size);
    return readByte(port);
}

void DmaController::ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value)
{
    static_cast<void>(size);
    writeByte(port, static_cast<std::uint8_t>(value));
}

std::uint8_t DmaController::readByte(std::uint16_t port)
{
    if (port <= FirstControllerLastPort) {
        if (port < 0x08)
            return readChannel(m_controllers[0], static_cast<std::uint8_t>(port), 0);
        return readControl(m_controllers[0], static_cast<std::uint8_t>(port - 0x08));
    }

    if (port >= PageRegisterFirstPort && port <= PageRegisterLastPort)
        return readPage(port);

    if (port >= SecondControllerFirstPort && port <= SecondControllerLastPort) {
        const std::uint8_t registerIndex = static_cast<std::uint8_t>((port - SecondControllerFirstPort) >> 1);
        if (registerIndex < 0x08)
            return readChannel(m_controllers[1], registerIndex, 1);
        return readControl(m_controllers[1], static_cast<std::uint8_t>(registerIndex - 0x08));
    }

    return 0xff;
}

void DmaController::writeByte(std::uint16_t port, std::uint8_t value)
{
    if (port <= FirstControllerLastPort) {
        if (port < 0x08)
            writeChannel(m_controllers[0], static_cast<std::uint8_t>(port), 0, value);
        else
            writeControl(m_controllers[0], static_cast<std::uint8_t>(port - 0x08), value);
        return;
    }

    if (port >= PageRegisterFirstPort && port <= PageRegisterLastPort) {
        writePage(port, value);
        return;
    }

    if (port >= SecondControllerFirstPort && port <= SecondControllerLastPort) {
        const std::uint8_t registerIndex = static_cast<std::uint8_t>((port - SecondControllerFirstPort) >> 1);
        if (registerIndex < 0x08)
            writeChannel(m_controllers[1], registerIndex, 1, value);
        else
            writeControl(m_controllers[1], static_cast<std::uint8_t>(registerIndex - 0x08), value);
    }
}

std::uint8_t DmaController::readChannel(Controller& controller, std::uint8_t registerIndex, std::uint8_t transferShift)
{
    const std::uint8_t channelIndex = registerIndex >> 1;
    if (channelIndex >= ControllerChannelCount)
        return 0xff;

    Channel& channel = controller.channels[channelIndex];
    const bool countRegister = (registerIndex & 1) != 0;
    const bool decrement = (channel.mode & 0x20) != 0;
    const std::uint16_t value = countRegister
        ? static_cast<std::uint16_t>((channel.baseCount << transferShift) - channel.currentCount)
        : static_cast<std::uint16_t>(channel.currentAddress + (decrement ? -channel.currentCount : channel.currentCount));

    const std::uint8_t shift = static_cast<std::uint8_t>(transferShift + (controller.flipFlopHighByte ? 8 : 0));
    controller.flipFlopHighByte = !controller.flipFlopHighByte;
    return static_cast<std::uint8_t>(value >> shift);
}

void DmaController::writeChannel(Controller& controller, std::uint8_t registerIndex, std::uint8_t transferShift, std::uint8_t value)
{
    const std::uint8_t channelIndex = registerIndex >> 1;
    if (channelIndex >= ControllerChannelCount)
        return;

    Channel& channel = controller.channels[channelIndex];
    std::uint16_t& baseRegister = (registerIndex & 1) != 0 ? channel.baseCount : channel.baseAddress;
    if (controller.flipFlopHighByte) {
        baseRegister = static_cast<std::uint16_t>((baseRegister & 0x00ff) | (static_cast<std::uint16_t>(value) << 8));
        channel.currentAddress = static_cast<std::uint16_t>(channel.baseAddress << transferShift);
        channel.currentCount = 0;
    } else {
        baseRegister = static_cast<std::uint16_t>((baseRegister & 0xff00) | value);
    }
    controller.flipFlopHighByte = !controller.flipFlopHighByte;
}

std::uint8_t DmaController::readControl(Controller& controller, std::uint8_t registerIndex)
{
    switch (registerIndex) {
    case 0x00: {
        const std::uint8_t value = controller.status;
        controller.status &= 0xf0;
        return value;
    }
    case 0x01:
        return controller.mask & ControllerMask;
    default:
        return 0;
    }
}

void DmaController::writeControl(Controller& controller, std::uint8_t registerIndex, std::uint8_t value)
{
    const std::uint8_t channelIndex = value & 0x03;
    switch (registerIndex) {
    case 0x00:
        controller.command = value;
        break;
    case 0x01:
        if (value & RequestBit) {
            controller.request |= static_cast<std::uint8_t>(1u << channelIndex);
            controller.status |= static_cast<std::uint8_t>(1u << (channelIndex + 4));
        } else {
            controller.request &= static_cast<std::uint8_t>(~(1u << channelIndex));
            controller.status &= static_cast<std::uint8_t>(~(1u << (channelIndex + 4)));
        }
        controller.status &= static_cast<std::uint8_t>(~(1u << channelIndex));
        break;
    case 0x02:
        if (value & RequestBit)
            controller.mask |= static_cast<std::uint8_t>(1u << channelIndex);
        else
            controller.mask &= static_cast<std::uint8_t>(~(1u << channelIndex));
        controller.mask &= ControllerMask;
        break;
    case 0x03:
        controller.channels[channelIndex].mode = value;
        break;
    case 0x04:
        controller.flipFlopHighByte = false;
        break;
    case 0x05:
        resetController(controller);
        break;
    case 0x06:
        controller.mask = 0;
        break;
    case 0x07:
        controller.mask = value & ControllerMask;
        break;
    default:
        break;
    }
}

std::uint8_t DmaController::readPage(std::uint16_t port) const
{
    const std::uint8_t channel = pageRegisterChannel(port);
    if (channel == 0xff)
        return 0;
    return m_controllers[channel >> 2].channels[channel & 0x03].page;
}

void DmaController::writePage(std::uint16_t port, std::uint8_t value)
{
    const std::uint8_t channel = pageRegisterChannel(port);
    if (channel == 0xff)
        return;
    m_controllers[channel >> 2].channels[channel & 0x03].page = value;
}

void DmaController::resetController(Controller& controller)
{
    controller.command = 0;
    controller.status = 0;
    controller.request = 0;
    controller.mask = ControllerMask;
    controller.flipFlopHighByte = false;
}

} // namespace tinyvmm
