#include "platform/Logging.h"

#include "platform/ConsoleStream.h"

#include <cstdint>
#include <iostream>
#include <mutex>
#include <span>

namespace tinyvmm {

namespace {

    std::mutex s_loggerMutex;
    LoggerConfig s_loggerConfig;

    [[nodiscard]] bool shouldLog(LogLevel messageLevel, LogLevel threshold)
    {
        return static_cast<int>(messageLevel) >= static_cast<int>(threshold);
    }

    void writeToStream(ConsoleStream& stream, std::string_view line)
    {
        const auto* data = reinterpret_cast<const std::uint8_t*>(line.data());
        stream.write({ data, line.size() });
    }

} // namespace

LoggerConfig loggerConfig()
{
    std::lock_guard lock(s_loggerMutex);
    return s_loggerConfig;
}

void configureLogger(const LoggerConfig& config)
{
    std::lock_guard lock(s_loggerMutex);
    s_loggerConfig = config;
}

void detail::logFormattedMessage(LogLevel level, std::string message)
{
    std::lock_guard lock(s_loggerMutex);
    if (!s_loggerConfig.enabled || !shouldLog(level, s_loggerConfig.level))
        return;

    const std::string line = "[tinyvmm:" + std::string(logLevelTag(level)) + "] " + message + '\n';
    if (s_loggerConfig.stream) {
        writeToStream(*s_loggerConfig.stream, line);
        return;
    }

    // Default diagnostics go to stderr so guest serial stdout stays clean unless
    // [logging] explicitly routes tinyvmm logs to stdio.
    std::cerr << line;
}

} // namespace tinyvmm
