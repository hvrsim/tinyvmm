#include "platform/ConsoleHost.h"

#include "platform/Console.h"
#include "platform/Logging.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <exception>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <termios.h>
#include <unistd.h>

namespace tinyvmm {

namespace {

    // There is a single controlling terminal, so its pre-raw state lives in one
    // place the async-signal handler can reach to restore it before the process
    // dies on an uncaught Ctrl-C / kill.
    termios g_savedTermios {};
    volatile std::sig_atomic_t g_rawModeActive = 0;
    int g_rawModeFd = -1;

    void restoreTerminal()
    {
        if (g_rawModeActive) {
            ::tcsetattr(g_rawModeFd, TCSANOW, &g_savedTermios);
            g_rawModeActive = 0;
        }
    }

    extern "C" void terminalSignalHandler(int signalNumber)
    {
        restoreTerminal();
        ::signal(signalNumber, SIG_DFL);
        ::raise(signalNumber);
    }

} // namespace

// Puts the host terminal in full raw mode: no line discipline, no echo, no output
// post-processing and no signal-generating characters. Ctrl-C is delivered to
// the guest as byte 0x03; Ctrl-A then X is tinyvmm's own escape to quit.
class TerminalRawMode {
public:
    explicit TerminalRawMode(int fd)
        : m_fd(fd)
    {
        if (::tcgetattr(m_fd, &m_original) < 0)
            return;

        g_savedTermios = m_original;
        g_rawModeFd = m_fd;

        termios raw = m_original;
        raw.c_iflag &= ~(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
        raw.c_oflag &= ~OPOST;
        raw.c_lflag &= ~(ECHO | ECHONL | ICANON | IEXTEN | ISIG);
        raw.c_cflag &= ~(CSIZE | PARENB);
        raw.c_cflag |= CS8;
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        if (::tcsetattr(m_fd, TCSANOW, &raw) < 0)
            return;

        m_active = true;
        g_rawModeActive = 1;
        installSignalHandlers();
    }

    ~TerminalRawMode()
    {
        if (m_active) {
            ::tcsetattr(m_fd, TCSANOW, &m_original);
            g_rawModeActive = 0;
        }
    }

    TerminalRawMode(const TerminalRawMode&) = delete;
    TerminalRawMode& operator=(const TerminalRawMode&) = delete;

    [[nodiscard]] bool active() const { return m_active; }

private:
    static void installSignalHandlers()
    {
        struct sigaction action {};
        action.sa_handler = terminalSignalHandler;
        ::sigemptyset(&action.sa_mask);
        action.sa_flags = 0;
        for (int signalNumber : { SIGINT, SIGTERM, SIGQUIT, SIGHUP })
            ::sigaction(signalNumber, &action, nullptr);
    }

    int m_fd { -1 };
    termios m_original {};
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

    int wake[2];
    if (::pipe(wake) < 0) {
        logWarning("console input disabled: cannot create wake pipe: {}", std::strerror(errno));
        return;
    }
    ::fcntl(wake[0], F_SETFL, O_NONBLOCK);
    m_wakeReadHandle = wake[0];
    m_wakeWriteHandle = wake[1];

    for (Console* console : m_consoles) {
        if (console->inputIsTerminal()) {
            m_rawMode = std::make_unique<TerminalRawMode>(console->inputDescriptor());
            if (!m_rawMode->active())
                logWarning("console raw mode unavailable: Ctrl-C may terminate tinyvmm and Ctrl-A X may not work");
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
        ::close(static_cast<int>(m_wakeReadHandle));
        m_wakeReadHandle = -1;
    }
    if (m_wakeWriteHandle >= 0) {
        ::close(static_cast<int>(m_wakeWriteHandle));
        m_wakeWriteHandle = -1;
    }
}

void ConsoleHost::wake()
{
    if (m_wakeWriteHandle < 0)
        return;

    const std::uint8_t token = 0;
    ssize_t result = 0;
    do {
        result = ::write(static_cast<int>(m_wakeWriteHandle), &token, 1);
    } while (result < 0 && errno == EINTR);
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
    // Deduplicate input descriptors: a source shared by several consoles (for
    // instance stdin) is polled once and read by whichever registered first, so
    // a keystroke is never split across devices.
    std::vector<Console*> active;
    std::vector<int> fds;
    for (Console* console : m_consoles) {
        if (!console->inputEnabled())
            continue;
        const int fd = console->inputDescriptor();
        if (fd < 0 || std::find(fds.begin(), fds.end(), fd) != fds.end())
            continue;
        active.push_back(console);
        fds.push_back(fd);
    }

    std::vector<pollfd> pollfds;
    while (!m_stopRequested) {
        pollfds.clear();
        pollfds.push_back({ .fd = static_cast<int>(m_wakeReadHandle), .events = POLLIN, .revents = 0 });
        for (int fd : fds)
            pollfds.push_back({ .fd = fd, .events = POLLIN, .revents = 0 });

        const int ready = ::poll(pollfds.data(), static_cast<nfds_t>(pollfds.size()), -1);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            logWarning("console input loop stopped: poll failed: {}", std::strerror(errno));
            return;
        }

        if (pollfds[0].revents & POLLIN) {
            std::array<std::uint8_t, 64> drain {};
            while (::read(static_cast<int>(m_wakeReadHandle), drain.data(), drain.size()) > 0) { }
            if (m_stopRequested)
                return;
        }

        for (std::size_t i = fds.size(); i-- > 0;) {
            const short revents = pollfds[i + 1].revents;
            if (revents == 0)
                continue;

            bool keep = true;
            if (revents & POLLIN) {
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
            }

            const bool hangup = (revents & (POLLERR | POLLNVAL)) != 0
                || ((revents & POLLHUP) != 0 && (revents & POLLIN) == 0);
            if (!keep || hangup) {
                active.erase(active.begin() + static_cast<std::ptrdiff_t>(i));
                fds.erase(fds.begin() + static_cast<std::ptrdiff_t>(i));
            }
        }
    }
}

} // namespace tinyvmm
