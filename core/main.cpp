#include "core/AcpiPlatform.h"
#include "core/Console.h"
#include "core/ConsoleStream.h"
#include "core/Logging.h"
#include "core/Machine.h"
#include "core/NetworkBackend.h"
#include "devices/acpi/AcpiPm.h"
#include "devices/char/Cmos.h"
#include "devices/char/DebugConsole.h"
#include "devices/char/Uart16550.h"
#include "devices/debug/DebugExit.h"
#include "devices/pci/PciHostBridge.h"
#include "devices/virtio/VirtioBlk.h"
#include "devices/virtio/VirtioNet.h"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <initializer_list>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using namespace tinyvmm;

// 16-bit real-mode payload executed at guest physical address 0 when no kernel
// image is supplied. For each character it loads AL and writes it to the 0xE9
// debug console, then halts. This exercises the full
// memory -> vCPU -> I/O-exit -> device -> halt path end to end.
//
//   mov al, <ch> ; out 0xe9, al   (repeated for "tinyvmm\n")
//   hlt
// clang-format off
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
// clang-format on

enum class ConsoleKind {
    Debug,
    Serial,
};

struct ConsoleSpec {
    ConsoleKind kind;
    std::string filePath;
};

struct ConsoleConfig {
    std::vector<ConsoleSpec> specs;
};

struct NetworkConfig {
    bool enabled { false };
    std::string tapName;
    std::array<std::uint8_t, 6> mac { VirtioNet::DefaultMac };
};

// Per-kind host destinations resolved from the command line. Each entry in paths
// names one host sink ("" means the process stdio); a console with more than one
// entry fans its output out to all of them.
struct ConsoleTargets {
    bool enabled { false };
    std::vector<std::string> paths;
};

struct ResolvedConsoles {
    ConsoleTargets debug;
    ConsoleTargets serial;
};

void printUsage(std::string_view program)
{
    logInfo("usage: {} [--kernel <pvh-elf>] [--initrd <path>] [--disk <image>] [--net tap=<ifname>[,mac=<addr>]] [--firmware <path>] [--memory <MiB>] [--cmdline <args>] [--console <kind>[,file=<path>]] [--help]", program);
    logInfo("  --kernel <pvh-elf>        PVH direct-boot a kernel/firmware (e.g. CloudHv OVMF)");
    logInfo("  --initrd <path>           initramfs to hand the PVH kernel as a boot module");
    logInfo("  --disk <image>            attach a raw disk image as a virtio-blk device");
    logInfo("  --net tap=<ifname>[,mac=<addr>]  attach a virtio-net device to a Linux TAP interface");
    logInfo("  --console <kind>[,file=path]  enable debug or serial console output");
    logInfo("  --firmware/--bios <path>  boot a legacy firmware image from the reset vector");
    logInfo("  --cmdline <args>          kernel command line passed via PVH boot info");
    logInfo("  with no kernel/firmware/image, a built-in demo payload is executed");
}

ConsoleKind parseConsoleKind(std::string_view value)
{
    if (value == "debug")
        return ConsoleKind::Debug;
    if (value == "serial")
        return ConsoleKind::Serial;
    throw std::invalid_argument("unknown console kind '" + std::string(value) + "'");
}

ConsoleSpec parseConsoleSpec(std::string_view value)
{
    const std::size_t comma = value.find(',');
    const std::string_view kind = value.substr(0, comma);
    if (kind.empty())
        throw std::invalid_argument("--console requires a kind");

    ConsoleSpec spec {
        .kind = parseConsoleKind(kind),
        .filePath = {},
    };

    if (comma == std::string_view::npos)
        return spec;

    const std::string_view option = value.substr(comma + 1);
    constexpr std::string_view FilePrefix = "file=";
    if (!option.starts_with(FilePrefix) || option.find(',', FilePrefix.size()) != std::string_view::npos)
        throw std::invalid_argument("--console supports only one optional file=<path> parameter");

    const std::string_view path = option.substr(FilePrefix.size());
    if (path.empty())
        throw std::invalid_argument("--console file path must not be empty");

    spec.filePath = path;
    return spec;
}

std::uint8_t hexDigit(char value)
{
    if (value >= '0' && value <= '9')
        return static_cast<std::uint8_t>(value - '0');
    if (value >= 'a' && value <= 'f')
        return static_cast<std::uint8_t>(value - 'a' + 10);
    if (value >= 'A' && value <= 'F')
        return static_cast<std::uint8_t>(value - 'A' + 10);
    throw std::invalid_argument("invalid MAC address hex digit");
}

std::array<std::uint8_t, 6> parseMacAddress(std::string_view value)
{
    if (value.size() != 17)
        throw std::invalid_argument("MAC address must use xx:xx:xx:xx:xx:xx format");

    std::array<std::uint8_t, 6> mac {};
    for (std::size_t i = 0; i < mac.size(); ++i) {
        const std::size_t offset = i * 3;
        if (i != mac.size() - 1 && value[offset + 2] != ':')
            throw std::invalid_argument("MAC address must use xx:xx:xx:xx:xx:xx format");
        mac[i] = static_cast<std::uint8_t>((hexDigit(value[offset]) << 4) | hexDigit(value[offset + 1]));
    }
    if ((mac[0] & 0x01) != 0)
        throw std::invalid_argument("virtio-net MAC address must be unicast");
    return mac;
}

NetworkConfig parseNetworkSpec(std::string_view value)
{
    NetworkConfig config;
    config.enabled = true;

    while (!value.empty()) {
        const std::size_t comma = value.find(',');
        const std::string_view option = value.substr(0, comma);
        constexpr std::string_view TapPrefix = "tap=";
        constexpr std::string_view MacPrefix = "mac=";

        if (option.starts_with(TapPrefix)) {
            config.tapName = option.substr(TapPrefix.size());
            if (config.tapName.empty())
                throw std::invalid_argument("--net tap name must not be empty");
        } else if (option.starts_with(MacPrefix)) {
            config.mac = parseMacAddress(option.substr(MacPrefix.size()));
        } else {
            throw std::invalid_argument("--net supports tap=<ifname> and optional mac=<addr>");
        }

        if (comma == std::string_view::npos)
            break;
        value = value.substr(comma + 1);
    }

    if (config.tapName.empty())
        throw std::invalid_argument("--net requires tap=<ifname>");
    return config;
}

ConsoleTargets& targetFor(ResolvedConsoles& consoles, ConsoleKind kind)
{
    switch (kind) {
    case ConsoleKind::Debug:
        return consoles.debug;
    case ConsoleKind::Serial:
        return consoles.serial;
    }
    throw std::invalid_argument("invalid console kind");
}

// Resolves which consoles to instantiate and where each one's output goes. With
// no --console flags the supplied defaults are enabled on stdio; otherwise every
// --console spec enables its kind and appends its host destination.
ResolvedConsoles resolveConsoles(const ConsoleConfig& config, std::initializer_list<ConsoleKind> defaultKinds)
{
    ResolvedConsoles consoles;
    if (config.specs.empty()) {
        for (ConsoleKind kind : defaultKinds) {
            ConsoleTargets& targets = targetFor(consoles, kind);
            targets.enabled = true;
            targets.paths.emplace_back();
        }
        return consoles;
    }

    for (const ConsoleSpec& spec : config.specs) {
        ConsoleTargets& targets = targetFor(consoles, spec.kind);
        targets.enabled = true;
        targets.paths.push_back(spec.filePath);
    }
    return consoles;
}

// Binds a console's resolved host destinations, sharing one stream per distinct
// destination via the registry so output is not duplicated and input is not
// double-read.
void bindConsoleStreams(Console& console, ConsoleStreamRegistry& registry, const ConsoleTargets& targets)
{
    for (const std::string& path : targets.paths) {
        if (path.empty())
            console.bindStream(registry.stdio());
        else
            console.bindStream(registry.file(path));
    }
}

// Direct-boots a PVH kernel or firmware (CloudHv OVMF, a PVH Linux kernel, ...).
// No fw_cfg: the VMM hands the guest an hvm_start_info struct via %ebx. The COM1
// serial console and the 0x402 debug port are routed to stdout.
int runKernel(MachineConfig config, const std::string& diskPath, const NetworkConfig& networkConfig, const ConsoleConfig& consoleConfig)
{
    Machine machine(config);

    ConsoleStreamRegistry registry;
    const ResolvedConsoles consoles = resolveConsoles(consoleConfig, { ConsoleKind::Serial, ConsoleKind::Debug });

    Uart16550 serialConsole(machine.legacyInterruptController());
    std::optional<DebugConsole> firmwareDebug;
    DebugExit debugExit;
    AcpiPm acpiPm;
    Cmos cmos(config.memorySizeBytes);
    PciHostBridge pciHostBridge;
    PciEcamWindow pciEcamWindow(pciHostBridge);

    machine.addIoDevice(Uart16550::Com1Base, Uart16550::Com1Base + Uart16550::PortCount - 1, serialConsole);
    if (consoles.serial.enabled) {
        bindConsoleStreams(serialConsole, registry, consoles.serial);
        machine.attachConsole(serialConsole);
    }
    if (consoles.debug.enabled) {
        firmwareDebug.emplace(DebugConsole::Mode::QemuDebugcon);
        bindConsoleStreams(*firmwareDebug, registry, consoles.debug);
        machine.addIoDevice(DebugConsole::OvmfDebugPort, DebugConsole::OvmfDebugPort, *firmwareDebug);
        machine.attachConsole(*firmwareDebug);
    }
    machine.addIoDevice(DebugExit::Port, DebugExit::Port, debugExit);
    machine.addIoDevice(AcpiPmSleepControlPort, AcpiPmResetPort, acpiPm);
    machine.addIoDevice(Cmos::IndexPort, Cmos::DataPort, cmos);
    machine.addIoDevice(PciHostBridge::ConfigAddressPort, PciHostBridge::LastPort, pciHostBridge);
    machine.addMmioDevice(PciHostBridge::MmioWindowBase, PciHostBridge::MmioWindowSize, pciHostBridge);
    machine.addMmioDevice(PciHostBridge::EcamBase, PciHostBridge::EcamWindowSize, pciEcamWindow);

    std::optional<VirtioBlk> disk;
    std::optional<VirtioNet> net;
    if (!diskPath.empty()) {
        disk.emplace(diskPath, machine.guestRam(), machine.msiController());
        pciHostBridge.addDevice(0, 1, 0, *disk);
    }
    if (networkConfig.enabled) {
        net.emplace(createTapNetworkBackend(networkConfig.tapName), machine.guestRam(), machine.msiController(), networkConfig.mac);
        pciHostBridge.addDevice(0, 2, 0, *net);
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
int runFirmware(MachineConfig config, const NetworkConfig& networkConfig, const ConsoleConfig& consoleConfig)
{
    Machine machine(config);

    ConsoleStreamRegistry registry;
    const ResolvedConsoles consoles = resolveConsoles(consoleConfig, { ConsoleKind::Serial, ConsoleKind::Debug });

    Uart16550 serialConsole(machine.legacyInterruptController());
    std::optional<DebugConsole> firmwareDebug;
    std::optional<VirtioNet> net;
    Cmos cmos(config.memorySizeBytes);
    AcpiPm acpiPm;
    PciHostBridge pciHostBridge;
    PciEcamWindow pciEcamWindow(pciHostBridge);

    machine.addIoDevice(Uart16550::Com1Base, Uart16550::Com1Base + Uart16550::PortCount - 1, serialConsole);
    if (consoles.serial.enabled) {
        bindConsoleStreams(serialConsole, registry, consoles.serial);
        machine.attachConsole(serialConsole);
    }
    if (consoles.debug.enabled) {
        firmwareDebug.emplace(DebugConsole::Mode::QemuDebugcon);
        bindConsoleStreams(*firmwareDebug, registry, consoles.debug);
        machine.addIoDevice(DebugConsole::OvmfDebugPort, DebugConsole::OvmfDebugPort, *firmwareDebug);
        machine.attachConsole(*firmwareDebug);
    }
    machine.addIoDevice(Cmos::IndexPort, Cmos::DataPort, cmos);
    machine.addIoDevice(AcpiPmSleepControlPort, AcpiPmResetPort, acpiPm);
    machine.addIoDevice(PciHostBridge::ConfigAddressPort, PciHostBridge::LastPort, pciHostBridge);
    machine.addMmioDevice(PciHostBridge::MmioWindowBase, PciHostBridge::MmioWindowSize, pciHostBridge);
    machine.addMmioDevice(PciHostBridge::EcamBase, PciHostBridge::EcamWindowSize, pciEcamWindow);
    if (networkConfig.enabled) {
        net.emplace(createTapNetworkBackend(networkConfig.tapName), machine.guestRam(), machine.msiController(), networkConfig.mac);
        pciHostBridge.addDevice(0, 2, 0, *net);
    }
    logInfo("booting firmware on the {} backend with {} MiB of RAM",
        machine.hypervisorName(), config.memorySizeBytes >> 20);
    machine.run();
    logInfo("guest halted");
    return EXIT_SUCCESS;
}

// Boots the built-in real-mode demo payload over the 0xE9 debug console.
int runDemo(MachineConfig config, const ConsoleConfig& consoleConfig)
{
    Machine machine(config);

    ConsoleStreamRegistry registry;
    const ResolvedConsoles consoles = resolveConsoles(consoleConfig, { ConsoleKind::Debug });

    std::optional<DebugConsole> debugConsole;
    Uart16550 serialConsole(machine.legacyInterruptController());

    if (consoles.debug.enabled) {
        debugConsole.emplace(DebugConsole::Mode::Bochs);
        bindConsoleStreams(*debugConsole, registry, consoles.debug);
        machine.addIoDevice(DebugConsole::Port, DebugConsole::Port, *debugConsole);
        machine.attachConsole(*debugConsole);
    }
    machine.addIoDevice(Uart16550::Com1Base, Uart16550::Com1Base + Uart16550::PortCount - 1, serialConsole);
    if (consoles.serial.enabled) {
        bindConsoleStreams(serialConsole, registry, consoles.serial);
        machine.attachConsole(serialConsole);
    }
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
    try {
        std::string_view program = argc > 0 ? argv[0] : "tinyvmm";
        std::span<char*> arguments(argv, static_cast<std::size_t>(argc));

        MachineConfig config;
        ConsoleConfig consoleConfig;
        NetworkConfig networkConfig;
        std::string diskPath;
        bool memorySpecified = false;
        for (std::size_t i = 1; i < arguments.size(); ++i) {
            std::string_view argument = arguments[i];
            if (argument == "--memory" && i + 1 < arguments.size()) {
                config.memorySizeBytes = std::strtoull(arguments[++i], nullptr, 10) * 1024 * 1024;
                memorySpecified = true;
            } else if (argument == "--kernel" && i + 1 < arguments.size()) {
                config.kernelPath = arguments[++i];
            } else if (argument == "--initrd" && i + 1 < arguments.size()) {
                config.initrdPath = arguments[++i];
            } else if (argument == "--disk" && i + 1 < arguments.size()) {
                diskPath = arguments[++i];
            } else if (argument == "--net" && i + 1 < arguments.size()) {
                networkConfig = parseNetworkSpec(arguments[++i]);
            } else if (argument == "--console") {
                if (i + 1 >= arguments.size())
                    throw std::invalid_argument("--console requires a value");
                consoleConfig.specs.push_back(parseConsoleSpec(arguments[++i]));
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

        if (kernelMode)
            return runKernel(std::move(config), diskPath, networkConfig, consoleConfig);
        return firmwareMode ? runFirmware(std::move(config), networkConfig, consoleConfig) : runDemo(std::move(config), consoleConfig);
    } catch (const std::exception& error) {
        logError("fatal: {}", error.what());
        return EXIT_FAILURE;
    }
}
