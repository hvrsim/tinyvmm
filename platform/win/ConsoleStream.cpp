#include "platform/ConsoleStream.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <conio.h>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <limits>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace tinyvmm {

namespace {

    [[nodiscard]] std::string errnoMessage(std::string_view prefix)
    {
        std::array<char, 256> message {};
        strerror_s(message.data(), message.size(), errno);
        return std::string(prefix) + ": " + message.data();
    }

    [[nodiscard]] std::wstring widenUtf8(std::string_view text)
    {
        if (text.empty())
            return {};
        const int required = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            text.data(), static_cast<int>(text.size()), nullptr, 0);
        if (required <= 0)
            throw std::runtime_error("path is not valid UTF-8");
        std::wstring wide(static_cast<std::size_t>(required), L'\0');
        ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            text.data(), static_cast<int>(text.size()), wide.data(), required);
        return wide;
    }

    [[nodiscard]] int openOutputFile(std::string_view path)
    {
        const std::string ownedPath(path);
        HANDLE handle = ::CreateFileW(widenUtf8(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ,
            nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            throw std::runtime_error("cannot open console log '" + ownedPath
                + "' (Windows error " + std::to_string(::GetLastError()) + ")");
        }

        const int fd = ::_open_osfhandle(reinterpret_cast<std::intptr_t>(handle), _O_BINARY | _O_WRONLY);
        if (fd < 0) {
            ::CloseHandle(handle);
            throw std::runtime_error(errnoMessage("cannot wrap console log '" + ownedPath + "'"));
        }
        return fd;
    }

    [[nodiscard]] int stdoutDescriptor()
    {
        const int fd = ::_fileno(stdout);
        if (fd >= 0)
            ::_setmode(fd, _O_BINARY);
        return fd;
    }

    [[nodiscard]] int stdinDescriptor()
    {
        const int fd = ::_fileno(stdin);
        if (fd >= 0)
            ::_setmode(fd, _O_BINARY);
        return fd;
    }

    int closeDescriptor(int fd)
    {
        return ::_close(fd);
    }

    [[nodiscard]] bool descriptorIsTerminal(int fd)
    {
        return fd >= 0 && ::_isatty(fd) != 0;
    }

    [[nodiscard]] HANDLE descriptorHandle(int fd)
    {
        if (fd < 0)
            return INVALID_HANDLE_VALUE;
        const intptr_t handle = ::_get_osfhandle(fd);
        if (handle == -1)
            return INVALID_HANDLE_VALUE;
        return reinterpret_cast<HANDLE>(handle);
    }

    [[nodiscard]] bool handleIsConsole(HANDLE handle)
    {
        DWORD mode = 0;
        return handle != INVALID_HANDLE_VALUE && ::GetConsoleMode(handle, &mode) != 0;
    }

    [[nodiscard]] bool enableVirtualTerminalOutput(HANDLE handle, std::uint32_t& originalMode)
    {
        DWORD mode = 0;
        if (!::GetConsoleMode(handle, &mode))
            return false;
        originalMode = mode;
        mode |= ENABLE_PROCESSED_OUTPUT;
#if defined(ENABLE_VIRTUAL_TERMINAL_PROCESSING)
        mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
#endif
        return ::SetConsoleMode(handle, mode) != 0;
    }

    [[nodiscard]] DWORD transferChunkSize(std::size_t size)
    {
        return static_cast<DWORD>(std::min<std::size_t>(size, std::numeric_limits<DWORD>::max()));
    }

} // namespace

std::shared_ptr<ConsoleStream> ConsoleStream::stdio()
{
    return std::shared_ptr<ConsoleStream>(new ConsoleStream(stdoutDescriptor(), false, stdinDescriptor(), false, "stdio"));
}

std::shared_ptr<ConsoleStream> ConsoleStream::file(std::string_view path)
{
    std::string ownedPath(path);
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
    , m_outputHandle(descriptorHandle(outputFd))
    , m_inputHandle(descriptorHandle(inputFd))
    , m_outputIsTerminal(handleIsConsole(static_cast<HANDLE>(m_outputHandle)))
    , m_asyncOutput(m_outputIsTerminal)
{
    if (m_outputIsTerminal)
        m_outputModeChanged = enableVirtualTerminalOutput(static_cast<HANDLE>(m_outputHandle), m_originalOutputMode);
    if (m_asyncOutput)
        startOutputThread();
}

ConsoleStream::~ConsoleStream()
{
    stopOutputThread();
    if (m_outputModeChanged)
        ::SetConsoleMode(static_cast<HANDLE>(m_outputHandle), m_originalOutputMode);
    if (m_ownsInput && m_inputFd >= 0 && m_inputFd != m_outputFd)
        closeDescriptor(m_inputFd);
    if (m_ownsOutput && m_outputFd >= 0)
        closeDescriptor(m_outputFd);
}

void ConsoleStream::startOutputThread()
{
    m_outputThread = std::thread(&ConsoleStream::runOutputThread, this);
}

void ConsoleStream::stopOutputThread()
{
    if (!m_outputThread.joinable())
        return;
    m_outputStop.store(true, std::memory_order_release);
    m_outputReady.notify_all();
    m_outputThread.join();
}

void ConsoleStream::runOutputThread()
{
    std::vector<std::uint8_t> batch;
    for (;;) {
        {
            std::unique_lock lock(m_outputMutex);
            m_outputReady.wait(lock, [&] {
                return m_outputStop.load(std::memory_order_acquire) || !m_pendingOutput.empty();
            });
            if (!m_pendingOutput.empty())
                m_outputReady.wait_for(lock, std::chrono::milliseconds(1));
            if (m_outputStop.load(std::memory_order_acquire) && m_pendingOutput.empty())
                return;
            batch.swap(m_pendingOutput);
        }

        try {
            writeImmediate(batch);
        } catch (...) {
            m_outputFailed.store(true, std::memory_order_release);
            return;
        }
        batch.clear();
    }
}

void ConsoleStream::writeImmediate(std::span<const std::uint8_t> bytes)
{
    HANDLE handle = static_cast<HANDLE>(m_outputHandle);
    if (handle == INVALID_HANDLE_VALUE)
        return;

    std::size_t written = 0;
    while (written < bytes.size()) {
        DWORD moved = 0;
        const DWORD chunk = transferChunkSize(bytes.size() - written);
        if (!::WriteFile(handle, bytes.data() + written, chunk, &moved, nullptr)) {
            throw std::runtime_error("failed to write guest console output to '" + m_name
                + "' (Windows error " + std::to_string(::GetLastError()) + ")");
        }
        if (moved == 0)
            throw std::runtime_error("failed to write guest console output to '" + m_name + "'");
        written += moved;
    }
}

void ConsoleStream::write(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty() || m_outputFd < 0)
        return;

    if (m_outputFailed.load(std::memory_order_acquire))
        throw std::runtime_error("guest console output thread failed for '" + m_name + "'");

    if (m_asyncOutput) {
        bool shouldWake = false;
        {
            std::lock_guard lock(m_outputMutex);
            shouldWake = m_pendingOutput.empty();
            m_pendingOutput.insert(m_pendingOutput.end(), bytes.begin(), bytes.end());
        }
        if (shouldWake)
            m_outputReady.notify_one();
        return;
    }

    writeImmediate(bytes);
}

std::size_t ConsoleStream::read(std::span<std::uint8_t> bytes)
{
    if (m_inputFd < 0 || m_inputClosed || bytes.empty())
        return 0;

    HANDLE handle = static_cast<HANDLE>(m_inputHandle);
    if (handle == INVALID_HANDLE_VALUE)
        return 0;

    DWORD count = 0;
    const DWORD chunk = transferChunkSize(bytes.size());
    if (!::ReadFile(handle, bytes.data(), chunk, &count, nullptr)) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF) {
            m_inputClosed = true;
            return 0;
        }
        throw std::runtime_error("failed to read guest console input from '" + m_name
            + "' (Windows error " + std::to_string(error) + ")");
    }
    if (count == 0) {
        m_inputClosed = true;
        return 0;
    }
    return count;
}

std::shared_ptr<ConsoleStream> ConsoleStreamRegistry::stdio()
{
    if (m_stdio)
        throw std::invalid_argument("console target 'stdio' is already in use");
    m_stdio = ConsoleStream::stdio();
    return m_stdio;
}

std::shared_ptr<ConsoleStream> ConsoleStreamRegistry::file(std::string_view path)
{
    const auto match = std::find_if(m_files.begin(), m_files.end(), [path](const auto& stream) {
        return stream->name() == path;
    });
    if (match != m_files.end())
        throw std::invalid_argument("console target '" + std::string(path) + "' is already in use");

    std::shared_ptr<ConsoleStream> stream = ConsoleStream::file(path);
    m_files.push_back(stream);
    return stream;
}

} // namespace tinyvmm
