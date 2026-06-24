#pragma once

#include <atomic>
#include <memory>
#include <thread>
#include <vector>

namespace tinyvmm {

class Console;
class TerminalRawMode;

// The host-side input event loop shared by every guest console. A single
// background thread polls all readable console descriptors at once and hands
// ready bytes to the owning Console; there are no per-device threads and no
// periodic wake-ups, so an idle guest costs nothing and a keystroke is delivered
// as soon as poll() returns.
//
// While running, the controlling terminal is switched to raw mode the way QEMU's
// stdio chardev does it, and restored when the loop stops (or the process is
// interrupted). Consoles must be registered before start(); the loop is stopped
// by stop() or the destructor, which joins the thread before returning.
class ConsoleHost {
public:
    ConsoleHost();
    ~ConsoleHost();

    ConsoleHost(const ConsoleHost&) = delete;
    ConsoleHost& operator=(const ConsoleHost&) = delete;

    void registerConsole(Console& console);

    void start();
    void stop();

private:
    void run();
    void wake();

    std::vector<Console*> m_consoles;
    std::thread m_thread;
    std::atomic_bool m_stopRequested { false };
    int m_wakeReadFd { -1 };
    int m_wakeWriteFd { -1 };
    std::unique_ptr<TerminalRawMode> m_rawMode;
    bool m_running { false };
};

} // namespace tinyvmm
