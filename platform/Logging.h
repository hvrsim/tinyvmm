#pragma once

#include <format>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

namespace tinyvmm {

class ConsoleStream;

enum class LogLevel {
    Info,
    Warning,
    Error,
};

struct LoggerConfig {
    bool enabled { true };
    LogLevel level { LogLevel::Info };
    std::shared_ptr<ConsoleStream> stream {};
};

[[nodiscard]] constexpr std::string_view logLevelTag(LogLevel level)
{
    switch (level) {
    case LogLevel::Info:
        return "info";
    case LogLevel::Warning:
        return "warn";
    case LogLevel::Error:
        return "error";
    }
    return "?";
}

[[nodiscard]] LoggerConfig loggerConfig();
void configureLogger(const LoggerConfig& config);

namespace detail {
    void logFormattedMessage(LogLevel level, std::string message);
} // namespace detail

template <typename... Args>
void logMessage(LogLevel level, std::format_string<Args...> format, Args&&... args)
{
    detail::logFormattedMessage(level, std::format(format, std::forward<Args>(args)...));
}

template <typename... Args>
void logInfo(std::format_string<Args...> format, Args&&... args)
{
    logMessage(LogLevel::Info, format, std::forward<Args>(args)...);
}

template <typename... Args>
void logWarning(std::format_string<Args...> format, Args&&... args)
{
    logMessage(LogLevel::Warning, format, std::forward<Args>(args)...);
}

template <typename... Args>
void logError(std::format_string<Args...> format, Args&&... args)
{
    logMessage(LogLevel::Error, format, std::forward<Args>(args)...);
}

} // namespace tinyvmm
