#pragma once

#include "core/ConsoleStream.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace tinyvmm {

// Base class for guest character consoles (the debug port and the 16550 UART).
// It owns the host-side byte streams so a device only has to call
// write()/writeByte() to emit guest output, and overrides receive() to consume
// host input. The host file descriptors, the input event loop, and the terminal
// handling all live in core (ConsoleStream / ConsoleHost) — device models never
// spawn threads or poll descriptors themselves.
//
// Output is fanned out to every bound stream. Input is only ever pulled from a
// single readable stream and only for consoles that opted in (acceptsInput);
// a write-only console such as the debug port never claims an input source.
class Console {
public:
    virtual ~Console() = default;

    Console(const Console&) = delete;
    Console& operator=(const Console&) = delete;

    // Binds a host stream. The first readable stream becomes the input source
    // for an input-capable console; every stream receives fanned-out output.
    void bindStream(std::shared_ptr<ConsoleStream> stream);

    // Guest -> host.
    void write(std::span<const std::uint8_t> bytes);
    void writeByte(std::uint8_t byte);

    // Host -> guest plumbing, driven by ConsoleHost.
    [[nodiscard]] bool inputEnabled() const { return m_input != nullptr; }
    [[nodiscard]] bool inputIsTerminal() const { return m_input && m_input->isTerminal(); }
    [[nodiscard]] int inputDescriptor() const;
    // Reads any pending host bytes and dispatches them to receive(). Returns
    // false once the input source has reached end of file.
    [[nodiscard]] bool pumpInput();
    [[nodiscard]] std::size_t readInput(std::span<std::uint8_t> bytes);
    void dispatchInput(std::span<const std::uint8_t> bytes);

protected:
    explicit Console(bool acceptsInput)
        : m_acceptsInput(acceptsInput)
    {
    }

    // Hands freshly read host bytes to the guest-facing model. The default is a
    // no-op so write-only consoles need no boilerplate; readable consoles
    // override it. Called on the ConsoleHost thread, so override implementations
    // must guard any state shared with the vCPU thread.
    virtual void receive(std::span<const std::uint8_t> bytes);

private:
    std::vector<std::shared_ptr<ConsoleStream>> m_outputs;
    std::shared_ptr<ConsoleStream> m_input;
    bool m_acceptsInput { false };
};

} // namespace tinyvmm
