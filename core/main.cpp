#include "core/Logging.h"
#include "core/Machine.h"
#include "devices/tty/DebugConsole.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <span>
#include <string_view>

namespace {

using namespace tinyvmm;

// 16-bit real-mode payload executed at guest physical address 0 when no kernel
// image is supplied. For each character it loads AL and writes it to the 0xE9
// debug console, then halts. This exercises the full
// memory -> vCPU -> I/O-exit -> device -> halt path end to end.
//
//   mov al, <ch> ; out 0xe9, al   (repeated for "tinyvmm\n")
//   hlt
constexpr std::array<std::uint8_t, 33> demoPayload {
    0xb0, 0x74, 0xe6, 0xe9, // 't'
    0xb0, 0x69, 0xe6, 0xe9, // 'i'
    0xb0, 0x6e, 0xe6, 0xe9, // 'n'
    0xb0, 0x79, 0xe6, 0xe9, // 'y'
    0xb0, 0x76, 0xe6, 0xe9, // 'v'
    0xb0, 0x6d, 0xe6, 0xe9, // 'm'
    0xb0, 0x6d, 0xe6, 0xe9, // 'm'
    0xb0, 0x0a, 0xe6, 0xe9, // '\n'
    0xf4, // hlt
};

void printUsage(std::string_view program)
{
    logInfo("usage: {} [--memory <MiB>] [--help]", program);
    logInfo("  with no image supplied, a built-in demo payload is executed");
}

} // namespace

int main(int argc, char** argv)
{
    std::string_view program = argc > 0 ? argv[0] : "tinyvmm";
    std::span<char*> arguments(argv, static_cast<std::size_t>(argc));

    MachineConfig config;
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        std::string_view argument = arguments[i];
        if (argument == "--memory" && i + 1 < arguments.size()) {
            config.memorySizeBytes = std::strtoull(arguments[++i], nullptr, 10) * 1024 * 1024;
        } else if (argument == "--help") {
            printUsage(program);
            return EXIT_SUCCESS;
        } else {
            logWarning("ignoring unknown argument '{}'", argument);
        }
    }

    try {
        Machine machine(config);

        DebugConsole debugConsole;
        machine.addIoDevice(DebugConsole::Port, DebugConsole::Port, debugConsole);

        machine.loadImage(std::span<const std::uint8_t>(demoPayload), 0);

        logInfo("booting guest on the {} backend with {} MiB of RAM",
            machine.hypervisorName(), config.memorySizeBytes >> 20);
        machine.run();
        logInfo("guest halted cleanly");
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        logError("fatal: {}", error.what());
        return EXIT_FAILURE;
    }
}
