#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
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
    void setQuitHandler(std::function<void()> handler);

    void start();
    void stop();

private:
    void run();
    void wake();
    void requestQuit();
    [[nodiscard]] std::vector<std::uint8_t> filterTerminalInput(std::span<const std::uint8_t> bytes);

    std::vector<Console*> m_consoles;
    std::thread m_thread;
    std::atomic_bool m_stopRequested { false };
    std::intptr_t m_wakeReadHandle { -1 };
    std::intptr_t m_wakeWriteHandle { -1 };
    std::unique_ptr<TerminalRawMode> m_rawMode;
    std::function<void()> m_quitHandler;
    bool m_escapePending { false };
    bool m_running { false };
};

} // namespace tinyvmm
