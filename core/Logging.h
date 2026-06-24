#pragma once

#include <format>
#include <iostream>
#include <string_view>
#include <utility>

namespace tinyvmm {

enum class LogLevel {
    Info,
    Warning,
    Error,
};

namespace detail {

    constexpr std::string_view logLevelTag(LogLevel level)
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

} // namespace detail

template <typename... Args>
void logMessage(LogLevel level, std::format_string<Args...> format, Args&&... args)
{
    // All hypervisor diagnostics go to stderr so the guest's serial console
    // (stdout) stays clean and machine-readable.
    std::cerr << "[tinyvmm:" << detail::logLevelTag(level) << "] "
              << std::format(format, std::forward<Args>(args)...) << '\n';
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
