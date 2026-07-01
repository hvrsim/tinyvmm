#include "platform/Console.h"

#include <algorithm>
#include <array>

namespace tinyvmm {

namespace {
    constexpr std::size_t InputBufferSize = 512;
} // namespace

void Console::bindStream(std::shared_ptr<ConsoleStream> stream)
{
    if (!stream)
        return;

    if (m_acceptsInput && !m_input && stream->readable())
        m_input = stream;

    if (std::find(m_outputs.begin(), m_outputs.end(), stream) == m_outputs.end())
        m_outputs.push_back(std::move(stream));
}

void Console::write(std::span<const std::uint8_t> bytes)
{
    for (const auto& output : m_outputs)
        output->write(bytes);
}

void Console::writeByte(std::uint8_t byte)
{
    write({ &byte, 1 });
}

int Console::inputDescriptor() const
{
    return m_input ? m_input->inputDescriptor() : -1;
}

std::size_t Console::readInput(std::span<std::uint8_t> bytes)
{
    if (!m_input)
        return 0;
    return m_input->read(bytes);
}

void Console::dispatchInput(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty())
        return;
    receive(bytes);
}

bool Console::pumpInput()
{
    if (!m_input)
        return false;

    std::array<std::uint8_t, InputBufferSize> buffer {};
    const std::size_t count = readInput(buffer);
    if (count > 0)
        dispatchInput(std::span(buffer).first(count));

    return !m_input->atEof();
}

void Console::receive(std::span<const std::uint8_t>)
{
}

} // namespace tinyvmm
