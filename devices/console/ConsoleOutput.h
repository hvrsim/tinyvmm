#pragma once

#include <cstdint>
#include <cstdio>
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
    [[nodiscard]] const std::string& key() const { return m_key; }

private:
    ConsoleOutputTarget(std::FILE* file, bool owned, bool lineBuffered, std::string key);

    std::FILE* m_file { nullptr };
    bool m_owned { false };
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

    void writeByte(std::uint8_t byte);
    void write(std::span<const std::uint8_t> bytes);

private:
    std::vector<std::shared_ptr<ConsoleOutputTarget>> m_targets;
};

} // namespace tinyvmm
