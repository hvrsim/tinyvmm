#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tinyvmm {

class ConsoleOutputTarget {
public:
    [[nodiscard]] static std::shared_ptr<ConsoleOutputTarget> createStdout();
    [[nodiscard]] static std::shared_ptr<ConsoleOutputTarget> createFile(std::string_view path);
    ~ConsoleOutputTarget();

    ConsoleOutputTarget(const ConsoleOutputTarget&) = delete;
    ConsoleOutputTarget& operator=(const ConsoleOutputTarget&) = delete;

    void write(std::span<const std::uint8_t> bytes);
    [[nodiscard]] std::size_t read(std::span<std::uint8_t> bytes);
    [[nodiscard]] bool readable() const { return m_inputFd >= 0; }
    [[nodiscard]] const std::string& key() const { return m_key; }

private:
    ConsoleOutputTarget(int outputFd, bool ownsOutput, int inputFd, bool ownsInput, bool lineBuffered, std::string key);

    int m_outputFd { -1 };
    int m_inputFd { -1 };
    bool m_ownsOutput { false };
    bool m_ownsInput { false };
    bool m_inputClosed { false };
    bool m_lineBuffered { false };
    std::string m_key;
};

class ConsoleOutputRegistry {
public:
    [[nodiscard]] std::shared_ptr<ConsoleOutputTarget> stdoutTarget();
    [[nodiscard]] std::shared_ptr<ConsoleOutputTarget> fileTarget(std::string_view path);

private:
    std::shared_ptr<ConsoleOutputTarget> m_stdout;
    std::vector<std::shared_ptr<ConsoleOutputTarget>> m_files;
};

// Host-side output fan-out for guest consoles. Multiple guest devices can share
// the same ConsoleOutputTarget, so identical stdout/file destinations are merged
// instead of opened independently.
class ConsoleOutput {
public:
    void addTarget(std::shared_ptr<ConsoleOutputTarget> target);

    [[nodiscard]] bool empty() const { return m_targets.empty(); }
    [[nodiscard]] bool readable() const;

    void writeByte(std::uint8_t byte);
    void write(std::span<const std::uint8_t> bytes);
    [[nodiscard]] std::size_t read(std::span<std::uint8_t> bytes);

private:
    std::vector<std::shared_ptr<ConsoleOutputTarget>> m_targets;
};

} // namespace tinyvmm
