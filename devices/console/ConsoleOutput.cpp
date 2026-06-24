#include "devices/console/ConsoleOutput.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace tinyvmm {

namespace {

    [[nodiscard]] std::string errnoMessage(std::string_view prefix)
    {
        return std::string(prefix) + ": " + std::strerror(errno);
    }

#ifdef _WIN32
    [[nodiscard]] bool isFifo(std::string_view)
    {
        return false;
    }

    [[nodiscard]] int openOutputFile(std::string_view path)
    {
        const std::string ownedPath(path);
        int fd = ::_open(ownedPath.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _S_IREAD | _S_IWRITE);
        if (fd < 0)
            throw std::runtime_error(errnoMessage(std::string("cannot open console log '") + ownedPath + "'"));
        return fd;
    }

    [[nodiscard]] int openFifo(std::string_view path)
    {
        return openOutputFile(path);
    }

    [[nodiscard]] int stdoutFileDescriptor()
    {
        return ::_fileno(stdout);
    }

    [[nodiscard]] int stdinFileDescriptor()
    {
        return -1;
    }

    int closeFileDescriptor(int fd)
    {
        return ::_close(fd);
    }

    [[nodiscard]] int writeFileDescriptor(int fd, const void* data, std::size_t size)
    {
        return ::_write(fd, data, static_cast<unsigned>(std::min<std::size_t>(size, UINT_MAX)));
    }
#else
    [[nodiscard]] bool isFifo(std::string_view path)
    {
        struct stat status {};
        if (::stat(std::string(path).c_str(), &status) < 0) {
            if (errno == ENOENT)
                return false;
            throw std::runtime_error(errnoMessage(std::string("cannot stat console target '") + std::string(path) + "'"));
        }
        return S_ISFIFO(status.st_mode);
    }

    [[nodiscard]] int openOutputFile(std::string_view path)
    {
        const std::string ownedPath(path);
        int fd = ::open(ownedPath.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (fd < 0)
            throw std::runtime_error(errnoMessage(std::string("cannot open console log '") + ownedPath + "'"));
        return fd;
    }

    [[nodiscard]] int openFifo(std::string_view path)
    {
        const std::string ownedPath(path);
        int fd = ::open(ownedPath.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            throw std::runtime_error(errnoMessage(std::string("cannot open console FIFO '") + ownedPath + "'"));
        return fd;
    }

    [[nodiscard]] int stdoutFileDescriptor()
    {
        return STDOUT_FILENO;
    }

    [[nodiscard]] int stdinFileDescriptor()
    {
        return STDIN_FILENO;
    }

    int closeFileDescriptor(int fd)
    {
        return ::close(fd);
    }

    [[nodiscard]] ssize_t writeFileDescriptor(int fd, const void* data, std::size_t size)
    {
        return ::write(fd, data, size);
    }
#endif

} // namespace

std::shared_ptr<ConsoleOutputTarget> ConsoleOutputTarget::createStdout()
{
    return std::shared_ptr<ConsoleOutputTarget>(new ConsoleOutputTarget(stdoutFileDescriptor(), false, stdinFileDescriptor(), false, true, "stdout"));
}

std::shared_ptr<ConsoleOutputTarget> ConsoleOutputTarget::createFile(std::string_view path)
{
    std::string ownedPath(path);
    if (isFifo(path)) {
        int fd = openFifo(path);
        return std::shared_ptr<ConsoleOutputTarget>(new ConsoleOutputTarget(fd, true, fd, false, false, std::move(ownedPath)));
    }

    int fd = openOutputFile(path);
    return std::shared_ptr<ConsoleOutputTarget>(new ConsoleOutputTarget(fd, true, -1, false, false, std::move(ownedPath)));
}

ConsoleOutputTarget::ConsoleOutputTarget(int outputFd, bool ownsOutput, int inputFd, bool ownsInput, bool lineBuffered, std::string key)
    : m_outputFd(outputFd)
    , m_inputFd(inputFd)
    , m_ownsOutput(ownsOutput)
    , m_ownsInput(ownsInput)
    , m_lineBuffered(lineBuffered)
    , m_key(std::move(key))
{
}

ConsoleOutputTarget::~ConsoleOutputTarget()
{
    if (m_ownsInput && m_inputFd >= 0 && m_inputFd != m_outputFd)
        closeFileDescriptor(m_inputFd);
    if (m_ownsOutput && m_outputFd >= 0)
        closeFileDescriptor(m_outputFd);
}

void ConsoleOutputTarget::write(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty())
        return;

    std::size_t written = 0;
    while (written < bytes.size()) {
        const auto result = writeFileDescriptor(m_outputFd, bytes.data() + written, bytes.size() - written);
        if (result < 0) {
            if (errno == EINTR)
                continue;
            throw std::runtime_error(errnoMessage(std::string("failed to write guest console output")
                + (m_key == "stdout" ? std::string() : " to '" + m_key + "'")));
        }
        if (result == 0)
            throw std::runtime_error("failed to write guest console output");
        written += static_cast<std::size_t>(result);
    }
}

std::size_t ConsoleOutputTarget::read(std::span<std::uint8_t> bytes)
{
    if (m_inputFd < 0 || m_inputClosed || bytes.empty())
        return 0;

#ifdef _WIN32
    return 0;
#else
    pollfd descriptor {
        .fd = m_inputFd,
        .events = POLLIN,
        .revents = 0,
    };

    int ready = 0;
    do {
        ready = ::poll(&descriptor, 1, 0);
    } while (ready < 0 && errno == EINTR);
    if (ready <= 0 || (descriptor.revents & POLLIN) == 0)
        return 0;

    const ssize_t result = ::read(m_inputFd, bytes.data(), bytes.size());
    if (result < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
            return 0;
        throw std::runtime_error(errnoMessage(std::string("failed to read guest console input")
            + (m_key == "stdout" ? std::string() : " from '" + m_key + "'")));
    }
    if (result == 0) {
        m_inputClosed = true;
        return 0;
    }
    return static_cast<std::size_t>(result);
#endif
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

bool ConsoleOutput::readable() const
{
    return std::any_of(m_targets.begin(), m_targets.end(), [](const auto& target) {
        return target->readable();
    });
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

std::size_t ConsoleOutput::read(std::span<std::uint8_t> bytes)
{
    std::size_t total = 0;
    for (const auto& target : m_targets) {
        total += target->read(bytes.subspan(total));
        if (total == bytes.size())
            break;
    }
    return total;
}

} // namespace tinyvmm
