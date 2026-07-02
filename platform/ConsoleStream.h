#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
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

#if defined(_WIN32)
    void startOutputThread();
    void stopOutputThread();
    void runOutputThread();
    void writeImmediate(std::span<const std::uint8_t> bytes);
#endif

    int m_outputFd { -1 };
    int m_inputFd { -1 };
    bool m_ownsOutput { false };
    bool m_ownsInput { false };
    bool m_inputClosed { false };
    bool m_inputIsTerminal { false };
    std::string m_name;

#if defined(_WIN32)
    void* m_outputHandle { nullptr };
    void* m_inputHandle { nullptr };
    bool m_outputIsTerminal { false };
    bool m_outputModeChanged { false };
    std::uint32_t m_originalOutputMode { 0 };
    bool m_asyncOutput { false };
    std::mutex m_outputMutex;
    std::condition_variable m_outputReady;
    std::vector<std::uint8_t> m_pendingOutput;
    std::thread m_outputThread;
    std::atomic_bool m_outputStop { false };
    std::atomic_bool m_outputFailed { false };
#endif
};

// Hands out host streams for guest consoles while rejecting duplicate
// destinations. A stdio or FIFO endpoint can have input, so two devices must not
// race to read from the same input fd.
class ConsoleStreamRegistry {
public:
    [[nodiscard]] std::shared_ptr<ConsoleStream> stdio();
    [[nodiscard]] std::shared_ptr<ConsoleStream> file(std::string_view path);

private:
    std::shared_ptr<ConsoleStream> m_stdio;
    std::vector<std::shared_ptr<ConsoleStream>> m_files;
};

} // namespace tinyvmm
