#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tinyvmm {

// A single host-side byte endpoint backing a guest console: the process stdio
// pair (stdout for output, stdin for input), a regular output file, or a
// bidirectional FIFO. The class owns its file descriptors and releases them in
// its destructor, so devices never touch raw host I/O themselves.
//
// read() is non-blocking and is meant to be called only after the owning event
// loop has seen the descriptor become readable.
class ConsoleStream {
public:
    [[nodiscard]] static std::shared_ptr<ConsoleStream> stdio();
    [[nodiscard]] static std::shared_ptr<ConsoleStream> file(std::string_view path);

    ~ConsoleStream();

    ConsoleStream(const ConsoleStream&) = delete;
    ConsoleStream& operator=(const ConsoleStream&) = delete;

    void write(std::span<const std::uint8_t> bytes);
    [[nodiscard]] std::size_t read(std::span<std::uint8_t> bytes);

    [[nodiscard]] bool readable() const { return m_inputFd >= 0 && !m_inputClosed; }
    [[nodiscard]] bool atEof() const { return m_inputClosed; }
    [[nodiscard]] bool isTerminal() const { return m_inputIsTerminal; }
    [[nodiscard]] int inputDescriptor() const { return m_inputClosed ? -1 : m_inputFd; }
    [[nodiscard]] std::string_view name() const { return m_name; }

private:
    ConsoleStream(int outputFd, bool ownsOutput, int inputFd, bool ownsInput, std::string name);

    int m_outputFd { -1 };
    int m_inputFd { -1 };
    bool m_ownsOutput { false };
    bool m_ownsInput { false };
    bool m_inputClosed { false };
    bool m_inputIsTerminal { false };
    std::string m_name;
};

// Hands out shared ConsoleStreams so several guest consoles routed to the same
// host destination share one endpoint. This keeps output from being duplicated
// and, crucially, stops two consoles from racing to read the same input fd.
class ConsoleStreamRegistry {
public:
    [[nodiscard]] std::shared_ptr<ConsoleStream> stdio();
    [[nodiscard]] std::shared_ptr<ConsoleStream> file(std::string_view path);

private:
    std::shared_ptr<ConsoleStream> m_stdio;
    std::vector<std::shared_ptr<ConsoleStream>> m_files;
};

} // namespace tinyvmm
