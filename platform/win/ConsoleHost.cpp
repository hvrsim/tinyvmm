#include "platform/ConsoleHost.h"

#include "platform/Console.h"
#include "platform/Logging.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <exception>
#include <io.h>
#include <utility>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace tinyvmm {

namespace {

    HANDLE g_rawModeHandle = INVALID_HANDLE_VALUE;
    DWORD g_savedConsoleMode = 0;
    bool g_rawModeActive = false;

    void restoreTerminal()
    {
        if (g_rawModeActive) {
            ::SetConsoleMode(g_rawModeHandle, g_savedConsoleMode);
            g_rawModeActive = false;
        }
    }

    BOOL WINAPI consoleControlHandler(DWORD)
    {
        restoreTerminal();
        return FALSE;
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

} // namespace

class TerminalRawMode {
public:
    explicit TerminalRawMode(HANDLE handle)
        : m_handle(handle)
    {
        if (m_handle == INVALID_HANDLE_VALUE)
            return;
        if (!::GetConsoleMode(m_handle, &m_original))
            return;

        DWORD raw = m_original;
        raw &= ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT | ENABLE_PROCESSED_INPUT);
#if defined(ENABLE_MOUSE_INPUT)
        raw &= ~ENABLE_MOUSE_INPUT;
#endif
#if defined(ENABLE_WINDOW_INPUT)
        raw &= ~ENABLE_WINDOW_INPUT;
#endif
#if defined(ENABLE_VIRTUAL_TERMINAL_INPUT)
        raw |= ENABLE_VIRTUAL_TERMINAL_INPUT;
#endif
        if (!::SetConsoleMode(m_handle, raw))
            return;

        m_active = true;
        g_rawModeHandle = m_handle;
        g_savedConsoleMode = m_original;
        g_rawModeActive = true;
        ::SetConsoleCtrlHandler(consoleControlHandler, TRUE);
    }

    ~TerminalRawMode()
    {
        if (m_active) {
            ::SetConsoleMode(m_handle, m_original);
            g_rawModeActive = false;
        }
    }

    TerminalRawMode(const TerminalRawMode&) = delete;
    TerminalRawMode& operator=(const TerminalRawMode&) = delete;

private:
    HANDLE m_handle { INVALID_HANDLE_VALUE };
    DWORD m_original { 0 };
    bool m_active { false };
};

ConsoleHost::ConsoleHost() = default;

ConsoleHost::~ConsoleHost()
{
    stop();
}

void ConsoleHost::registerConsole(Console& console)
{
    m_consoles.push_back(&console);
}

void ConsoleHost::setQuitHandler(std::function<void()> handler)
{
    m_quitHandler = std::move(handler);
}

void ConsoleHost::start()
{
    if (m_running)
        return;

    const bool anyInput = std::any_of(m_consoles.begin(), m_consoles.end(),
        [](const Console* console) { return console->inputEnabled(); });
    if (!anyInput)
        return;

    HANDLE wake = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!wake) {
        logWarning("console input disabled: cannot create wake event: {}", ::GetLastError());
        return;
    }
    m_wakeReadHandle = reinterpret_cast<std::intptr_t>(wake);
    m_wakeWriteHandle = reinterpret_cast<std::intptr_t>(wake);

    for (Console* console : m_consoles) {
        if (console->inputIsTerminal()) {
            m_rawMode = std::make_unique<TerminalRawMode>(descriptorHandle(console->inputDescriptor()));
            break;
        }
    }

    m_stopRequested = false;
    m_running = true;
    m_thread = std::thread(&ConsoleHost::run, this);
}

void ConsoleHost::stop()
{
    if (!m_running)
        return;

    m_stopRequested = true;
    wake();
    if (m_thread.joinable())
        m_thread.join();
    m_running = false;

    m_rawMode.reset();

    if (m_wakeReadHandle >= 0) {
        ::CloseHandle(reinterpret_cast<HANDLE>(m_wakeReadHandle));
        m_wakeReadHandle = -1;
        m_wakeWriteHandle = -1;
    }
}

void ConsoleHost::wake()
{
    if (m_wakeWriteHandle < 0)
        return;
    ::SetEvent(reinterpret_cast<HANDLE>(m_wakeWriteHandle));
}

void ConsoleHost::requestQuit()
{
    m_stopRequested = true;
    if (m_quitHandler)
        m_quitHandler();
    wake();
}

std::vector<std::uint8_t> ConsoleHost::filterTerminalInput(std::span<const std::uint8_t> bytes)
{
    constexpr std::uint8_t EscapePrefix = 0x01; // Ctrl-A.

    std::vector<std::uint8_t> filtered;
    filtered.reserve(bytes.size());
    for (std::uint8_t byte : bytes) {
        if (m_escapePending) {
            m_escapePending = false;
            if (byte == 'x' || byte == 'X') {
                requestQuit();
                continue;
            }
            filtered.push_back(EscapePrefix);
            filtered.push_back(byte);
            continue;
        }

        if (byte == EscapePrefix) {
            m_escapePending = true;
            continue;
        }
        filtered.push_back(byte);
    }
    return filtered;
}

void ConsoleHost::run()
{
    std::vector<Console*> active;
    std::vector<int> fds;
    for (Console* console : m_consoles) {
        if (!console->inputEnabled())
            continue;
        const int fd = console->inputDescriptor();
        if (fd < 0 || descriptorHandle(fd) == INVALID_HANDLE_VALUE
            || std::find(fds.begin(), fds.end(), fd) != fds.end())
            continue;
        active.push_back(console);
        fds.push_back(fd);
    }

    if (active.size() + 1 > MAXIMUM_WAIT_OBJECTS) {
        logWarning("console input disabled: too many input handles for WaitForMultipleObjects");
        return;
    }

    std::vector<HANDLE> handles;
    while (!m_stopRequested) {
        handles.clear();
        handles.push_back(reinterpret_cast<HANDLE>(m_wakeReadHandle));
        for (int fd : fds)
            handles.push_back(descriptorHandle(fd));

        const DWORD ready = ::WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, INFINITE);
        if (ready == WAIT_FAILED) {
            logWarning("console input loop stopped: WaitForMultipleObjects failed: {}", ::GetLastError());
            return;
        }
        if (ready == WAIT_OBJECT_0 && m_stopRequested)
            return;

        for (std::size_t i = active.size(); i-- > 0;) {
            if (::WaitForSingleObject(handles[i + 1], 0) != WAIT_OBJECT_0)
                continue;

            bool keep = true;
            try {
                std::array<std::uint8_t, 512> buffer {};
                const std::size_t count = active[i]->readInput(buffer);
                if (count > 0) {
                    const std::span bytes = std::span(buffer).first(count);
                    if (active[i]->inputIsTerminal()) {
                        const std::vector<std::uint8_t> filtered = filterTerminalInput(bytes);
                        active[i]->dispatchInput({ filtered.data(), filtered.size() });
                    } else {
                        active[i]->dispatchInput(bytes);
                    }
                }
                keep = active[i]->inputDescriptor() >= 0;
                if (m_stopRequested)
                    return;
            } catch (const std::exception& error) {
                logWarning("console input disabled: {}", error.what());
                keep = false;
            }

            if (!keep) {
                active.erase(active.begin() + static_cast<std::ptrdiff_t>(i));
                fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
    }
}

} // namespace tinyvmm
