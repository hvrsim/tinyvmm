#include "core/ConsoleStream.h"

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

    [[nodiscard]] int stdoutDescriptor()
    {
        return ::_fileno(stdout);
    }

    [[nodiscard]] int stdinDescriptor()
    {
        return -1;
    }

    int closeDescriptor(int fd)
    {
        return ::_close(fd);
    }

    [[nodiscard]] bool descriptorIsTerminal(int)
    {
        return false;
    }

    [[nodiscard]] int writeDescriptor(int fd, const void* data, std::size_t size)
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

    [[nodiscard]] int stdoutDescriptor()
    {
        return STDOUT_FILENO;
    }

    [[nodiscard]] int stdinDescriptor()
    {
        return STDIN_FILENO;
    }

    int closeDescriptor(int fd)
    {
        return ::close(fd);
    }

    [[nodiscard]] bool descriptorIsTerminal(int fd)
    {
        return fd >= 0 && ::isatty(fd) == 1;
    }

    [[nodiscard]] ssize_t writeDescriptor(int fd, const void* data, std::size_t size)
    {
        return ::write(fd, data, size);
    }
#endif

} // namespace

std::shared_ptr<ConsoleStream> ConsoleStream::stdio()
{
    return std::shared_ptr<ConsoleStream>(new ConsoleStream(stdoutDescriptor(), false, stdinDescriptor(), false, "stdio"));
}

std::shared_ptr<ConsoleStream> ConsoleStream::file(std::string_view path)
{
    std::string ownedPath(path);
    if (isFifo(path)) {
        int fd = openFifo(path);
        return std::shared_ptr<ConsoleStream>(new ConsoleStream(fd, true, fd, false, std::move(ownedPath)));
    }

    int fd = openOutputFile(path);
    return std::shared_ptr<ConsoleStream>(new ConsoleStream(fd, true, -1, false, std::move(ownedPath)));
}

ConsoleStream::ConsoleStream(int outputFd, bool ownsOutput, int inputFd, bool ownsInput, std::string name)
    : m_outputFd(outputFd)
    , m_inputFd(inputFd)
    , m_ownsOutput(ownsOutput)
    , m_ownsInput(ownsInput)
    , m_inputIsTerminal(descriptorIsTerminal(inputFd))
    , m_name(std::move(name))
{
}

ConsoleStream::~ConsoleStream()
{
    if (m_ownsInput && m_inputFd >= 0 && m_inputFd != m_outputFd)
        closeDescriptor(m_inputFd);
    if (m_ownsOutput && m_outputFd >= 0)
        closeDescriptor(m_outputFd);
}

void ConsoleStream::write(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty() || m_outputFd < 0)
        return;

    std::size_t written = 0;
    while (written < bytes.size()) {
        const auto result = writeDescriptor(m_outputFd, bytes.data() + written, bytes.size() - written);
        if (result < 0) {
            if (errno == EINTR)
                continue;
            throw std::runtime_error(errnoMessage("failed to write guest console output to '" + m_name + "'"));
        }
        if (result == 0)
            throw std::runtime_error("failed to write guest console output to '" + m_name + "'");
        written += static_cast<std::size_t>(result);
    }
}

std::size_t ConsoleStream::read(std::span<std::uint8_t> bytes)
{
    if (m_inputFd < 0 || m_inputClosed || bytes.empty())
        return 0;

#ifdef _WIN32
    return 0;
#else
    // A non-blocking read guarded by a zero-timeout poll so we never stall the
    // event loop, even if a shared descriptor was drained by another reader
    // between readiness notification and this call.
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
        throw std::runtime_error(errnoMessage("failed to read guest console input from '" + m_name + "'"));
    }
    if (result == 0) {
        m_inputClosed = true;
        return 0;
    }
    return static_cast<std::size_t>(result);
#endif
}

std::shared_ptr<ConsoleStream> ConsoleStreamRegistry::stdio()
{
    if (!m_stdio)
        m_stdio = ConsoleStream::stdio();
    return m_stdio;
}

std::shared_ptr<ConsoleStream> ConsoleStreamRegistry::file(std::string_view path)
{
    const auto match = std::find_if(m_files.begin(), m_files.end(), [path](const auto& stream) {
        return stream->name() == path;
    });
    if (match != m_files.end())
        return *match;

    std::shared_ptr<ConsoleStream> stream = ConsoleStream::file(path);
    m_files.push_back(stream);
    return stream;
}

} // namespace tinyvmm
