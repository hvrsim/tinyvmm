#include "devices/console/ConsoleOutput.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace tinyvmm {

namespace {

    [[nodiscard]] bool containsNewline(std::span<const std::uint8_t> bytes)
    {
        return std::memchr(bytes.data(), '\n', bytes.size()) != nullptr;
    }

} // namespace

std::shared_ptr<ConsoleOutputTarget> ConsoleOutputTarget::createStdout()
{
    return std::shared_ptr<ConsoleOutputTarget>(new ConsoleOutputTarget(stdout, false, true, "stdout"));
}

std::shared_ptr<ConsoleOutputTarget> ConsoleOutputTarget::createFile(std::string_view path)
{
    std::string ownedPath(path);
    std::FILE* file = std::fopen(ownedPath.c_str(), "wb");
    if (!file) {
        throw std::runtime_error("cannot open console log '" + ownedPath + "': "
            + std::strerror(errno));
    }
    return std::shared_ptr<ConsoleOutputTarget>(new ConsoleOutputTarget(file, true, false, std::move(ownedPath)));
}

ConsoleOutputTarget::ConsoleOutputTarget(std::FILE* file, bool owned, bool lineBuffered, std::string key)
    : m_file(file)
    , m_owned(owned)
    , m_lineBuffered(lineBuffered)
    , m_key(std::move(key))
{
}

ConsoleOutputTarget::~ConsoleOutputTarget()
{
    if (!m_file)
        return;

    std::fflush(m_file);
    if (m_owned)
        std::fclose(m_file);
}

void ConsoleOutputTarget::write(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty())
        return;

    if (std::fwrite(bytes.data(), 1, bytes.size(), m_file) != bytes.size()) {
        throw std::runtime_error("failed to write guest console output"
            + (m_key == "stdout" ? std::string() : " to '" + m_key + "'"));
    }
    if ((m_lineBuffered && containsNewline(bytes)) || std::ferror(m_file))
        std::fflush(m_file);
}

std::shared_ptr<ConsoleOutputTarget> ConsoleOutputRegistry::stdoutTarget()
{
    if (!m_stdout)
        m_stdout = ConsoleOutputTarget::createStdout();
    return m_stdout;
}

std::shared_ptr<ConsoleOutputTarget> ConsoleOutputRegistry::fileTarget(std::string_view path)
{
    const auto match = std::find_if(m_files.begin(), m_files.end(), [path](const auto& target) {
        return target->key() == path;
    });
    if (match != m_files.end())
        return *match;

    std::shared_ptr<ConsoleOutputTarget> target = ConsoleOutputTarget::createFile(path);
    m_files.push_back(target);
    return target;
}

void ConsoleOutput::addTarget(std::shared_ptr<ConsoleOutputTarget> target)
{
    if (!target)
        return;

    const auto match = std::find(m_targets.begin(), m_targets.end(), target);
    if (match == m_targets.end())
        m_targets.push_back(std::move(target));
}

void ConsoleOutput::writeByte(std::uint8_t byte)
{
    write({ &byte, 1 });
}

void ConsoleOutput::write(std::span<const std::uint8_t> bytes)
{
    for (const auto& target : m_targets)
        target->write(bytes);
}

} // namespace tinyvmm
