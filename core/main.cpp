#include "core/Logging.h"
#include "core/Machine.h"
#include "devices/debug/DebugExit.h"
#include "devices/pci/PciHostBridge.h"
#include "devices/rtc/Cmos.h"
#include "devices/serial/Uart16550.h"
#include "devices/tty/DebugConsole.h"
#include "devices/virtio/VirtioBlk.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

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
    logInfo("usage: {} [--kernel <pvh-elf>] [--firmware <path>] [--memory <MiB>] [--cmdline <args>] [--help]", program);
    logInfo("  --kernel <pvh-elf>        PVH direct-boot a kernel/firmware (e.g. CloudHv OVMF)");
    logInfo("  --disk <image>            attach a raw disk image as a virtio-blk device");
    logInfo("  --firmware/--bios <path>  boot a legacy firmware image from the reset vector");
    logInfo("  --cmdline <args>          kernel command line passed via PVH boot info");
    logInfo("  with no kernel/firmware/image, a built-in demo payload is executed");
}

// Direct-boots a PVH kernel or firmware (CloudHv OVMF, a PVH Linux kernel, ...).
// No fw_cfg: the VMM hands the guest an hvm_start_info struct via %ebx. The COM1
// serial console and the 0x402 debug port are routed to stdout.
int runKernel(MachineConfig config, const std::string& diskPath)
{
    Machine machine(config);

    Uart16550 serialConsole;
    DebugConsole firmwareDebug(stdout);
    DebugExit debugExit;
    PciHostBridge pciHostBridge;
    PciEcamWindow pciEcamWindow(pciHostBridge);

    machine.addIoDevice(Uart16550::Com1Base, Uart16550::Com1Base + Uart16550::PortCount - 1, serialConsole);
    machine.addIoDevice(DebugConsole::OvmfDebugPort, DebugConsole::OvmfDebugPort, firmwareDebug);
    machine.addIoDevice(DebugExit::Port, DebugExit::Port, debugExit);
    machine.addIoDevice(PciHostBridge::ConfigAddressPort, PciHostBridge::LastPort, pciHostBridge);
    machine.addMmioDevice(PciHostBridge::MmioWindowBase, PciHostBridge::MmioWindowSize, pciHostBridge);
    machine.addMmioDevice(PciHostBridge::EcamBase, PciHostBridge::EcamWindowSize, pciEcamWindow);

    std::optional<VirtioBlk> disk;
    if (!diskPath.empty()) {
        disk.emplace(diskPath, machine.guestRam());
        pciHostBridge.addDevice(0, 1, 0, *disk);
    }

    logInfo("PVH-booting kernel on the {} backend with {} MiB of RAM",
        machine.hypervisorName(), config.memorySizeBytes >> 20);
    machine.run();
    logInfo("guest halted");
    return EXIT_SUCCESS;
}

// Boots an x86 firmware image (SeaBIOS, OVMF, ...). The firmware runs from the
// reset vector with an in-kernel interrupt controller. Both its serial console
// (COM1, 0x3F8) and its debug port (0x402) are routed to stdout so the firmware
// banner is visible; hypervisor logs stay on stderr.
int runFirmware(MachineConfig config)
{
    Machine machine(config);

    Uart16550 serialConsole; // COM1 -> stdout (the console over serial).
    DebugConsole firmwareDebug(stdout); // SeaBIOS/OVMF 0x402 debug port -> stdout.
    Cmos cmos(config.memorySizeBytes);
    PciHostBridge pciHostBridge;
    PciEcamWindow pciEcamWindow(pciHostBridge);

    machine.addIoDevice(Uart16550::Com1Base, Uart16550::Com1Base + Uart16550::PortCount - 1, serialConsole);
    machine.addIoDevice(DebugConsole::OvmfDebugPort, DebugConsole::OvmfDebugPort, firmwareDebug);
    machine.addIoDevice(Cmos::IndexPort, Cmos::DataPort, cmos);
    machine.addIoDevice(PciHostBridge::ConfigAddressPort, PciHostBridge::LastPort, pciHostBridge);
    machine.addMmioDevice(PciHostBridge::MmioWindowBase, PciHostBridge::MmioWindowSize, pciHostBridge);
    machine.addMmioDevice(PciHostBridge::EcamBase, PciHostBridge::EcamWindowSize, pciEcamWindow);

    logInfo("booting firmware on the {} backend with {} MiB of RAM",
        machine.hypervisorName(), config.memorySizeBytes >> 20);
    machine.run();
    logInfo("guest halted");
    return EXIT_SUCCESS;
}

// Boots the built-in real-mode demo payload over the 0xE9 debug console.
int runDemo(MachineConfig config)
{
    Machine machine(config);

    DebugConsole debugConsole;
    machine.addIoDevice(DebugConsole::Port, DebugConsole::Port, debugConsole);

    machine.loadImage(std::span<const std::uint8_t>(demoPayload), 0);

    logInfo("booting guest on the {} backend with {} MiB of RAM",
        machine.hypervisorName(), config.memorySizeBytes >> 20);
    machine.run();
    logInfo("guest halted cleanly");
    return EXIT_SUCCESS;
}

} // namespace

int main(int argc, char** argv)
{
    std::string_view program = argc > 0 ? argv[0] : "tinyvmm";
    std::span<char*> arguments(argv, static_cast<std::size_t>(argc));

    MachineConfig config;
    std::string diskPath;
    bool memorySpecified = false;
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        std::string_view argument = arguments[i];
        if (argument == "--memory" && i + 1 < arguments.size()) {
            config.memorySizeBytes = std::strtoull(arguments[++i], nullptr, 10) * 1024 * 1024;
            memorySpecified = true;
        } else if (argument == "--kernel" && i + 1 < arguments.size()) {
            config.kernelPath = arguments[++i];
        } else if (argument == "--disk" && i + 1 < arguments.size()) {
            diskPath = arguments[++i];
        } else if (argument == "--cmdline" && i + 1 < arguments.size()) {
            config.commandLine = arguments[++i];
        } else if ((argument == "--firmware" || argument == "--bios") && i + 1 < arguments.size()) {
            config.firmwarePath = arguments[++i];
        } else if (argument == "--help") {
            printUsage(program);
            return EXIT_SUCCESS;
        } else {
            logWarning("ignoring unknown argument '{}'", argument);
        }
    }

    const bool kernelMode = !config.kernelPath.empty();
    const bool firmwareMode = !kernelMode && !config.firmwarePath.empty();
    if (kernelMode) {
        config.enableInterruptController = true;
        config.bootMode = CpuBootMode::Pvh32;
        if (!memorySpecified)
            config.memorySizeBytes = 256ull * 1024 * 1024;
    } else if (firmwareMode) {
        config.enableInterruptController = true;
        config.bootMode = CpuBootMode::ResetVector;
        if (!memorySpecified)
            config.memorySizeBytes = 256ull * 1024 * 1024;
    }

    try {
        if (kernelMode)
            return runKernel(std::move(config), diskPath);
        return firmwareMode ? runFirmware(std::move(config)) : runDemo(std::move(config));
    } catch (const std::exception& error) {
        logError("fatal: {}", error.what());
        return EXIT_FAILURE;
    }
}
