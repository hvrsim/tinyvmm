#include "core/IniFile.h"
#include "core/Machine.h"
#include "core/SerialPort.h"
#include "core/acpi/AcpiPlatform.h"
#include "core/block/BlockPool.h"
#include "core/net/UserspaceNetwork.h"
#include "devices/char/Uart16550.h"
#include "devices/chipset/IoApic.h"
#include "devices/chipset/IsaDevice.h"
#include "devices/pci/PciHostBridge.h"
#include "devices/virtio/VirtioNet.h"
#include "devices/virtio/VirtioScsi.h"
#include "platform/BlockBackend.h"
#include "platform/Console.h"
#include "platform/ConsoleStream.h"
#include "platform/Logging.h"
#include "platform/NetworkBackend.h"
#include "platform/net/TapNetworkBackend.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace tinyvmm;

enum class BootKind {
    Kernel,
    Firmware,
};

struct DiskConfig {
    std::string path;
    bool readOnly { false };
    bool cdrom { false };
};

struct SerialConfig {
    std::size_t index { 0 };
    bool enabled { true };
    std::string output { "stdio" };
};

struct LoggingConfig {
    bool specified { false };
    bool enabled { true };
    std::string output;
    LogLevel level { LogLevel::Info };
};

enum class NetworkMode {
    Tap, // Variant 2: a Linux multiqueue TAP device.
    User, // Variant 1: the portable userspace NAT engine.
};

struct NetworkConfig {
    bool enabled { false };
    NetworkMode mode { NetworkMode::Tap };
    std::string tapName;
    std::array<std::uint8_t, 6> mac { VirtioNet::DefaultMac };
    bool macAddressPlaceholder { false };
    bool vhostOffload { true };
    std::optional<Ipv4Address> userDns;
};

struct VmConfig {
    MachineConfig machine;
    std::vector<DiskConfig> disks;
    std::vector<SerialConfig> serials;
    LoggingConfig logging;
    NetworkConfig network;
    BootKind bootKind { BootKind::Kernel };
};

struct ConfigParseState {
    VmConfig config;
    std::string systemFirmwarePath;
    std::string bootKernelPath;
    std::string bootInitrdPath;
    std::string bootCommandLine;
    bool systemFirmwareSpecified { false };
    bool memorySpecified { false };
    bool cpuCountSpecified { false };
    bool sawSerialSection { false };
    bool sawLoggingSection { false };
    std::array<bool, X86SerialPortCount> serialSectionSeen {};
    std::vector<std::size_t> diskSectionIndices;
};

struct CommandLine {
    std::filesystem::path configPath;
    bool checkConfig { false };
    bool showHelp { false };
};

class ScopedLoggerConfig {
public:
    explicit ScopedLoggerConfig(const LoggerConfig& config)
        : m_previous(loggerConfig())
    {
        configureLogger(config);
    }

    ~ScopedLoggerConfig()
    {
        configureLogger(m_previous);
    }

    ScopedLoggerConfig(const ScopedLoggerConfig&) = delete;
    ScopedLoggerConfig& operator=(const ScopedLoggerConfig&) = delete;

private:
    LoggerConfig m_previous;
};

void printUsage(std::string_view program)
{
    logInfo("usage: {} [--config <config.ini>|<config.ini>] [--check-config] [--help]", program);
    logInfo("  defaults to ./config.ini when no config path is supplied");
    logInfo("  INI sections: one [system], [boot], [net], and [logging]; repeat [serial.N] and [disk]/[disk.N]");
    logInfo("  [system]: firmware-path=<PVH firmware>, memory=<MiB>, cpus=<count>");
    logInfo("  [boot]: kernel=<PVH kernel>, initrd=<path>, cmdline=<path-or-raw-text>");
    logInfo("  [serial.N]: enabled=<true|false>, output=<stdio|path>");
    logInfo("  [net]: mode=<tap|user>, tap-device=<name> (implies tap), vhost-offload=<true|false>, mac-address=<xx:..>, dns=<a.b.c.d>");
    logInfo("  [logging]: enabled=<true|false>, output=<stdio|path>, level=<info|warn|error>");
    logInfo("  [disk]/[disk.N]: filepath=<raw image or .iso>, read-only=<true|false> (ISO images are always read-only)");
}

[[nodiscard]] std::string linePrefix(std::size_t line)
{
    return "config line " + std::to_string(line) + ": ";
}

[[nodiscard]] std::string toLower(std::string_view value)
{
    std::string out(value);
    std::ranges::transform(out, out.begin(), [](unsigned char byte) {
        return static_cast<char>(std::tolower(byte));
    });
    return out;
}

[[nodiscard]] bool isKnownKey(std::string_view key, std::initializer_list<std::string_view> knownKeys)
{
    return std::ranges::find(knownKeys, key) != knownKeys.end();
}

void validateSectionKeys(const IniFile::Section& section, std::initializer_list<std::string_view> knownKeys)
{
    for (const IniFile::Entry& entry : section.entries) {
        if (!isKnownKey(entry.key, knownKeys))
            throw std::runtime_error(linePrefix(entry.line) + "unknown key '" + entry.key + "' in [" + section.name + "]");
    }

    for (std::size_t i = 0; i < section.entries.size(); ++i) {
        for (std::size_t j = i + 1; j < section.entries.size(); ++j) {
            if (section.entries[i].key == section.entries[j].key)
                throw std::runtime_error(linePrefix(section.entries[j].line) + "duplicate key '" + section.entries[j].key + "' in [" + section.name + "]");
        }
    }
}

[[nodiscard]] const IniFile::Entry* findEntry(const IniFile::Section& section, std::string_view key)
{
    const auto match = std::ranges::find_if(section.entries, [key](const IniFile::Entry& entry) {
        return entry.key == key;
    });
    return match == section.entries.end() ? nullptr : &*match;
}

template <typename T>
[[nodiscard]] T parseUnsigned(std::string_view value, std::string_view fieldName)
{
    T result {};
    const char* begin = value.data();
    const char* end = value.data() + value.size();
    const auto [ptr, error] = std::from_chars(begin, end, result);
    if (value.empty() || error != std::errc {} || ptr != end)
        throw std::invalid_argument(std::string(fieldName) + " must be an unsigned decimal integer");
    return result;
}

[[nodiscard]] bool parseBool(std::string_view value, std::string_view fieldName)
{
    const std::string lower = toLower(value);
    if (lower == "true" || lower == "yes" || lower == "1")
        return true;
    if (lower == "false" || lower == "no" || lower == "0")
        return false;
    throw std::invalid_argument(std::string(fieldName) + " must be true or false");
}

[[nodiscard]] LogLevel parseLogLevel(std::string_view value)
{
    const std::string lower = toLower(value);
    if (lower == "info")
        return LogLevel::Info;
    if (lower == "warn" || lower == "warning")
        return LogLevel::Warning;
    if (lower == "error")
        return LogLevel::Error;
    throw std::invalid_argument("logging.level must be info, warn, or error");
}

[[nodiscard]] std::filesystem::path expandTilde(std::string_view value)
{
    const std::string path(value);
    if (path == "~" || path.starts_with("~/")) {
#if defined(_WIN32)
        auto environmentVariable = [](const char* name) {
            char* buffer = nullptr;
            std::size_t size = 0;
            if (_dupenv_s(&buffer, &size, name) != 0 || !buffer)
                return std::string {};
            std::string result(buffer);
            std::free(buffer);
            return result;
        };
        std::string home = environmentVariable("HOME");
        if (home.empty())
            home = environmentVariable("USERPROFILE");
        if (home.empty())
            throw std::runtime_error("HOME is not set, cannot expand '~'");
        if (path == "~")
            return std::filesystem::path(home);
        return std::filesystem::path(home) / path.substr(2);
#else
        const char* home = std::getenv("HOME");
        if (!home || home[0] == '\0')
            throw std::runtime_error("HOME is not set, cannot expand '~'");
        if (path == "~")
            return std::filesystem::path(home);
        return std::filesystem::path(home) / path.substr(2);
#endif
    }
    return std::filesystem::path(path);
}

[[nodiscard]] std::filesystem::path absolutePath(std::string_view value)
{
    if (value.empty())
        throw std::invalid_argument("config path must not be empty");
    return std::filesystem::absolute(expandTilde(value)).lexically_normal();
}

[[nodiscard]] std::string configRelativePath(std::string_view value, const std::filesystem::path& configDirectory, std::string_view fieldName)
{
    if (value.empty())
        throw std::invalid_argument(std::string(fieldName) + " must not be empty");

    std::filesystem::path path = expandTilde(value);
    if (path.is_absolute())
        return path.lexically_normal().string();
    return (configDirectory / path).lexically_normal().string();
}

[[nodiscard]] std::string parseEndpointOutput(std::string_view value, const std::filesystem::path& configDirectory, std::string_view fieldName)
{
    if (value.empty())
        throw std::invalid_argument(std::string(fieldName) + " must not be empty");
    if (toLower(value) == "stdio")
        return "stdio";
    return configRelativePath(value, configDirectory, fieldName);
}

[[nodiscard]] std::string readTextFile(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("cannot open text file: " + path.string());

    std::string text(std::istreambuf_iterator<char>(file), {});
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
        text.pop_back();
    return text;
}

[[nodiscard]] std::string resolveCommandLine(std::string_view value, const std::filesystem::path& configDirectory)
{
    if (value.empty())
        return {};

    const std::filesystem::path candidate = configRelativePath(value, configDirectory, "boot.cmdline");
    std::error_code error;
    if (std::filesystem::is_regular_file(candidate, error))
        return readTextFile(candidate);
    return std::string(value);
}

[[nodiscard]] std::uint8_t hexDigit(char value)
{
    if (value >= '0' && value <= '9')
        return static_cast<std::uint8_t>(value - '0');
    if (value >= 'a' && value <= 'f')
        return static_cast<std::uint8_t>(value - 'a' + 10);
    if (value >= 'A' && value <= 'F')
        return static_cast<std::uint8_t>(value - 'A' + 10);
    throw std::invalid_argument("invalid MAC address hex digit");
}

[[nodiscard]] std::array<std::uint8_t, 6> parseMacAddress(std::string_view value)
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

[[nodiscard]] Ipv4Address parseIpv4Address(std::string_view value)
{
    std::array<std::uint8_t, 4> octets {};
    std::size_t octetIndex = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i <= value.size(); ++i) {
        if (i == value.size() || value[i] == '.') {
            if (octetIndex >= octets.size() || i == start)
                throw std::invalid_argument("IPv4 address must use a.b.c.d format");
            octets[octetIndex++] = parseUnsigned<std::uint8_t>(value.substr(start, i - start), "IPv4 octet");
            start = i + 1;
        }
    }
    if (octetIndex != octets.size())
        throw std::invalid_argument("IPv4 address must use a.b.c.d format");
    return Ipv4Address::fromOctets(octets[0], octets[1], octets[2], octets[3]);
}

[[nodiscard]] std::size_t parseSectionIndex(std::string_view sectionName, std::string_view prefix)
{
    if (!sectionName.starts_with(prefix))
        throw std::invalid_argument("invalid section name");
    const std::string_view suffix = sectionName.substr(prefix.size());
    return parseUnsigned<std::size_t>(suffix, std::string(sectionName) + " section index");
}

void parseSystemSection(ConfigParseState& state, const IniFile::Section& section, const std::filesystem::path& configDirectory)
{
    validateSectionKeys(section, { "firmware-path", "memory", "cpus" });

    if (const IniFile::Entry* entry = findEntry(section, "firmware-path")) {
        state.systemFirmwareSpecified = true;
        if (entry->value != "...")
            state.systemFirmwarePath = configRelativePath(entry->value, configDirectory, "system.firmware-path");
    }

    if (const IniFile::Entry* entry = findEntry(section, "memory")) {
        const std::uint64_t memoryMiB = parseUnsigned<std::uint64_t>(entry->value, "system.memory");
        if (memoryMiB == 0 || memoryMiB > std::numeric_limits<std::size_t>::max() / (1024ull * 1024ull))
            throw std::invalid_argument("system.memory is out of range");
        state.config.machine.memorySizeBytes = static_cast<std::size_t>(memoryMiB * 1024ull * 1024ull);
        state.memorySpecified = true;
    }

    if (const IniFile::Entry* entry = findEntry(section, "cpus")) {
        state.config.machine.cpuCount = parseUnsigned<std::uint32_t>(entry->value, "system.cpus");
        if (state.config.machine.cpuCount == 0 || state.config.machine.cpuCount > MaxVcpuCount)
            throw std::invalid_argument("system.cpus must be 1 through " + std::to_string(MaxVcpuCount));
        state.cpuCountSpecified = true;
    }
}

void parseBootSection(ConfigParseState& state, const IniFile::Section& section, const std::filesystem::path& configDirectory)
{
    validateSectionKeys(section, { "kernel", "initrd", "cmdline" });

    if (const IniFile::Entry* entry = findEntry(section, "kernel")) {
        if (entry->value != "...")
            state.bootKernelPath = configRelativePath(entry->value, configDirectory, "boot.kernel");
    }

    if (const IniFile::Entry* entry = findEntry(section, "initrd"))
        state.bootInitrdPath = configRelativePath(entry->value, configDirectory, "boot.initrd");

    if (const IniFile::Entry* entry = findEntry(section, "cmdline"))
        state.bootCommandLine = resolveCommandLine(entry->value, configDirectory);
}

void parseNetworkSection(ConfigParseState& state, const IniFile::Section& section)
{
    validateSectionKeys(section, { "mode", "tap-device", "vhost-offload", "mac-address", "dns" });

    NetworkConfig network;
    network.enabled = true;

    const IniFile::Entry* tapEntry = findEntry(section, "tap-device");
    if (tapEntry) {
        network.tapName = tapEntry->value;
        if (network.tapName.empty())
            throw std::invalid_argument("net.tap-device must not be empty");
    }

    const IniFile::Entry* modeEntry = findEntry(section, "mode");
    if (modeEntry) {
        const std::string mode = toLower(modeEntry->value);
        if (mode == "tap")
            network.mode = NetworkMode::Tap;
        else if (mode == "user" || mode == "nat" || mode == "emulated")
            network.mode = NetworkMode::User;
        else
            throw std::invalid_argument("net.mode must be 'tap' or 'user'");
    } else
        network.mode = NetworkMode::User;

    if (tapEntry)
        network.mode = NetworkMode::Tap;

    if (const IniFile::Entry* entry = findEntry(section, "vhost-offload"))
        network.vhostOffload = parseBool(entry->value, "net.vhost-offload");

    if (const IniFile::Entry* entry = findEntry(section, "mac-address")) {
        if (entry->value == "...")
            network.macAddressPlaceholder = true;
        else if (!entry->value.empty())
            network.mac = parseMacAddress(entry->value);
    }

    if (const IniFile::Entry* entry = findEntry(section, "dns"); entry && !entry->value.empty())
        network.userDns = parseIpv4Address(entry->value);

    if (network.mode == NetworkMode::Tap && network.tapName.empty())
        throw std::invalid_argument("[net] mode=tap requires tap-device");
    state.config.network = network;
}

[[nodiscard]] bool isIsoPath(const std::string& path)
{
    return toLower(std::filesystem::path(path).extension().string()) == ".iso";
}

void parseDiskSection(ConfigParseState& state, const IniFile::Section& section, const std::filesystem::path& configDirectory)
{
    validateSectionKeys(section, { "filepath", "read-only" });

    DiskConfig disk;
    if (const IniFile::Entry* entry = findEntry(section, "filepath"))
        disk.path = configRelativePath(entry->value, configDirectory, "disk.filepath");
    if (const IniFile::Entry* entry = findEntry(section, "read-only"))
        disk.readOnly = parseBool(entry->value, "disk.read-only");
    if (disk.path.empty())
        throw std::invalid_argument("[" + section.name + "] requires filepath");

    // ISO images are optical media: present them read-only with 2048-byte blocks.
    disk.cdrom = isIsoPath(disk.path);
    if (disk.cdrom)
        disk.readOnly = true;

    state.config.disks.push_back(std::move(disk));
}

void parseSerialSection(ConfigParseState& state, const IniFile::Section& section, const std::filesystem::path& configDirectory)
{
    validateSectionKeys(section, { "enabled", "output" });

    const std::size_t index = parseSectionIndex(section.name, "serial.");
    if (index >= X86SerialPortCount)
        throw std::invalid_argument("serial section index must be 0 through 3");
    if (state.serialSectionSeen[index])
        throw std::invalid_argument("duplicate [" + section.name + "] section");
    state.serialSectionSeen[index] = true;
    state.sawSerialSection = true;

    SerialConfig serial {
        .index = index,
        .enabled = true,
        .output = "stdio",
    };

    if (const IniFile::Entry* entry = findEntry(section, "enabled"))
        serial.enabled = parseBool(entry->value, "serial.enabled");

    if (const IniFile::Entry* entry = findEntry(section, "output")) {
        serial.output = parseEndpointOutput(entry->value, configDirectory, "serial.output");
    }

    state.config.serials.push_back(std::move(serial));
}

void parseLoggingSection(ConfigParseState& state, const IniFile::Section& section, const std::filesystem::path& configDirectory)
{
    validateSectionKeys(section, { "enabled", "output", "level" });

    LoggingConfig logging {
        .specified = true,
        .enabled = true,
        .output = "stdio",
        .level = LogLevel::Info,
    };

    if (const IniFile::Entry* entry = findEntry(section, "enabled"))
        logging.enabled = parseBool(entry->value, "logging.enabled");

    if (const IniFile::Entry* entry = findEntry(section, "output"))
        logging.output = parseEndpointOutput(entry->value, configDirectory, "logging.output");

    if (const IniFile::Entry* entry = findEntry(section, "level"))
        logging.level = parseLogLevel(entry->value);

    state.config.logging = std::move(logging);
}

void validateDiskSectionName(ConfigParseState& state, const IniFile::Section& section)
{
    if (section.name == "disk")
        return;

    const std::size_t index = parseSectionIndex(section.name, "disk.");
    if (std::ranges::find(state.diskSectionIndices, index) != state.diskSectionIndices.end())
        throw std::invalid_argument("duplicate [" + section.name + "] section");
    state.diskSectionIndices.push_back(index);
}

void parseIniSections(ConfigParseState& state, const IniFile& ini, const std::filesystem::path& configDirectory)
{
    bool sawSystem = false;
    bool sawBoot = false;
    bool sawNet = false;

    for (const IniFile::Section& section : ini.sections()) {
        if (section.name == "system") {
            if (sawSystem)
                throw std::invalid_argument("duplicate [system] section");
            sawSystem = true;
            parseSystemSection(state, section, configDirectory);
        } else if (section.name == "boot") {
            if (sawBoot)
                throw std::invalid_argument("duplicate [boot] section");
            sawBoot = true;
            parseBootSection(state, section, configDirectory);
        } else if (section.name == "net") {
            if (sawNet)
                throw std::invalid_argument("duplicate [net] section");
            sawNet = true;
            parseNetworkSection(state, section);
        } else if (section.name == "logging") {
            if (state.sawLoggingSection)
                throw std::invalid_argument("duplicate [logging] section");
            state.sawLoggingSection = true;
            parseLoggingSection(state, section, configDirectory);
        } else if (section.name == "disk" || section.name.starts_with("disk.")) {
            validateDiskSectionName(state, section);
            parseDiskSection(state, section, configDirectory);
        } else if (section.name.starts_with("serial.")) {
            parseSerialSection(state, section, configDirectory);
        } else {
            throw std::invalid_argument(linePrefix(section.line) + "unknown section [" + section.name + "]");
        }
    }
}

void finalizeSerialConfig(ConfigParseState& state)
{
    if (!state.sawSerialSection) {
        state.config.machine.serialPorts = DefaultSerialPorts;
        state.config.serials.push_back({ .index = 0, .enabled = true, .output = "stdio" });
        return;
    }

    state.config.machine.serialPorts.fill(false);
    for (const SerialConfig& serial : state.config.serials) {
        if (serial.enabled)
            state.config.machine.serialPorts[serial.index] = true;
    }
}

void finalizeLoggingConfig(ConfigParseState& state)
{
    if (state.config.logging.specified)
        return;

    const bool serialUsesStdio = std::ranges::any_of(state.config.serials, [](const SerialConfig& serial) {
        return serial.enabled && serial.output == "stdio";
    });
    state.config.logging.enabled = !serialUsesStdio;
}

void reserveEndpoint(std::vector<std::pair<std::string, std::string>>& endpoints, std::string_view output, std::string_view owner)
{
    const auto match = std::ranges::find_if(endpoints, [output](const auto& endpoint) {
        return endpoint.first == output;
    });
    if (match != endpoints.end())
        throw std::invalid_argument(std::string(owner) + " output '" + std::string(output) + "' is already used by " + match->second);
    endpoints.emplace_back(output, owner);
}

void validateUniqueEndpoints(const VmConfig& config)
{
    std::vector<std::pair<std::string, std::string>> endpoints;
    for (const SerialConfig& serial : config.serials) {
        if (serial.enabled)
            reserveEndpoint(endpoints, serial.output, "serial." + std::to_string(serial.index));
    }

    if (config.logging.specified && config.logging.enabled)
        reserveEndpoint(endpoints, config.logging.output, "logging");
}

void finalizeBootConfig(ConfigParseState& state)
{
    if (!state.bootKernelPath.empty()) {
        state.config.machine.kernelPath = std::move(state.bootKernelPath);
        state.config.machine.initrdPath = std::move(state.bootInitrdPath);
        state.config.machine.commandLine = std::move(state.bootCommandLine);
        state.config.bootKind = BootKind::Kernel;
    } else if (!state.systemFirmwarePath.empty()) {
        state.config.machine.kernelPath = std::move(state.systemFirmwarePath);
        state.config.bootKind = BootKind::Firmware;
    } else if (state.systemFirmwareSpecified) {
        throw std::invalid_argument("system.firmware-path is a placeholder and boot.kernel is not set");
    } else {
        throw std::invalid_argument("config requires boot.kernel or system.firmware-path");
    }

    state.config.machine.enableInterruptController = true;
    state.config.machine.bootMode = CpuBootMode::Pvh32;
    if (!state.memorySpecified)
        state.config.machine.memorySizeBytes = 256ull * 1024ull * 1024ull;
}

void validateCpuConfig(const ConfigParseState& state)
{
    if (!state.cpuCountSpecified)
        return;

    const unsigned hostCpus = std::thread::hardware_concurrency();
    if (hostCpus != 0 && state.config.machine.cpuCount > hostCpus)
        throw std::invalid_argument("system.cpus exceeds the host CPU count");
}

[[nodiscard]] VmConfig loadConfig(const std::filesystem::path& configPath)
{
    const IniFile ini = IniFile::parseFile(configPath.string());

    ConfigParseState state;
    parseIniSections(state, ini, configPath.parent_path());
    finalizeSerialConfig(state);
    finalizeLoggingConfig(state);
    validateUniqueEndpoints(state.config);
    finalizeBootConfig(state);
    validateCpuConfig(state);
    return std::move(state.config);
}

[[nodiscard]] std::filesystem::path defaultConfigPath()
{
    return absolutePath("config.ini");
}

[[nodiscard]] CommandLine parseCommandLine(std::string_view program, std::span<char*> arguments)
{
    CommandLine command {
        .configPath = {},
        .checkConfig = false,
        .showHelp = false,
    };
    bool configPathSpecified = false;

    for (std::size_t i = 1; i < arguments.size(); ++i) {
        const std::string_view argument = arguments[i];
        constexpr std::string_view ConfigPrefix = "--config=";

        if (argument == "--help") {
            command.showHelp = true;
        } else if (argument == "--check-config") {
            command.checkConfig = true;
        } else if (argument == "--config") {
            if (i + 1 >= arguments.size())
                throw std::invalid_argument("--config requires a path");
            if (configPathSpecified)
                throw std::invalid_argument("config path specified more than once");
            command.configPath = absolutePath(arguments[++i]);
            configPathSpecified = true;
        } else if (argument.starts_with(ConfigPrefix)) {
            if (configPathSpecified)
                throw std::invalid_argument("config path specified more than once");
            command.configPath = absolutePath(argument.substr(ConfigPrefix.size()));
            configPathSpecified = true;
        } else if (argument.starts_with("--")) {
            throw std::invalid_argument("runtime options moved to INI files; use '" + std::string(program) + " --config <path>'");
        } else {
            if (configPathSpecified)
                throw std::invalid_argument("config path specified more than once");
            command.configPath = absolutePath(argument);
            configPathSpecified = true;
        }
    }

    if (!command.showHelp && !configPathSpecified)
        command.configPath = defaultConfigPath();

    return command;
}

void emitConfigWarnings(const VmConfig& config)
{
    if (config.network.enabled && config.network.macAddressPlaceholder) {
        const auto& mac = config.network.mac;
        logWarning("net.mac-address is a placeholder; using default {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    }
}

[[nodiscard]] LoggerConfig runtimeLoggerConfig(const LoggingConfig& logging)
{
    LoggerConfig config {
        .enabled = logging.enabled,
        .level = logging.level,
        .stream = {},
    };

    if (!logging.enabled || logging.output.empty())
        return config;

    if (logging.output == "stdio")
        config.stream = ConsoleStream::stdio();
    else
        config.stream = ConsoleStream::file(logging.output);
    return config;
}

// Binds one guest console to one host destination. A regular file is output-only;
// a FIFO is bidirectional, as implemented by ConsoleStream.
void bindConsoleStream(Console& console, ConsoleStreamRegistry& registry, std::string_view output)
{
    if (output == "stdio")
        console.bindStream(registry.stdio());
    else
        console.bindStream(registry.file(output));
}

[[nodiscard]] std::uint8_t allocatePciDevice(std::uint8_t& nextDevice)
{
    if (nextDevice >= 32)
        throw std::runtime_error("too many PCI devices configured");
    return nextDevice++;
}

int runVirtualMachine(VmConfig config)
{
    Machine machine(config.machine);

    {
        ConsoleStreamRegistry registry;
        IsaDevice isaDevice(config.machine.memorySizeBytes);
        PciHostBridge pciHostBridge;
        PciEcamWindow pciEcamWindow(pciHostBridge);
        std::optional<IoApic> ioApic;
        LegacyInterruptController* legacyInterrupts = machine.legacyInterruptController();
        if (!legacyInterrupts && machine.msiController()) {
            ioApic.emplace(machine.msiController());
            machine.addMmioDevice(X86IoApicAddress, X86IoApicSize, *ioApic);
            legacyInterrupts = &*ioApic;
        }

        std::array<const SerialConfig*, X86SerialPortCount> serialConfigByIndex {};
        for (const SerialConfig& serialConfig : config.serials)
            serialConfigByIndex[serialConfig.index] = &serialConfig;

        std::vector<std::unique_ptr<Uart16550>> serialPorts;
        serialPorts.reserve(X86SerialPortCount);
        for (std::size_t index = 0; index < X86SerialPortCount; ++index) {
            const SerialPortDefinition& port = X86SerialPorts[index];
            auto serial = std::make_unique<Uart16550>(legacyInterrupts, port);
            if (const SerialConfig* serialConfig = serialConfigByIndex[index]; serialConfig && serialConfig->enabled) {
                bindConsoleStream(*serial, registry, serialConfig->output);
                machine.attachConsole(*serial);
            }
            machine.addIoDevice(port.base, static_cast<std::uint16_t>(port.base + Uart16550::PortCount - 1), *serial);
            serialPorts.push_back(std::move(serial));
        }

        machine.addIoDevice(IsaDevice::DebugExitPort, IsaDevice::DebugExitPort, isaDevice);
        machine.addIoDevice(AcpiPmSleepControlPort, AcpiPmTimerLastPort, isaDevice);
        machine.addIoDevice(IsaDevice::PicMasterCommandPort, IsaDevice::PicMasterDataPort, isaDevice);
        machine.addIoDevice(IsaDevice::PicSlaveCommandPort, IsaDevice::PicSlaveDataPort, isaDevice);
        machine.addIoDevice(IsaDevice::RtcIndexPort, IsaDevice::RtcDataPort, isaDevice);
        machine.addIoDevice(IsaDevice::I8042CommandPort, IsaDevice::I8042CommandPort, isaDevice);
        machine.addIoDevice(PciHostBridge::ConfigAddressPort, PciHostBridge::LastPort, pciHostBridge);
        machine.addMmioDevice(PciHostBridge::MmioWindowBase, PciHostBridge::MmioWindowSize, pciHostBridge);
        machine.addMmioDevice(PciHostBridge::EcamBase, PciHostBridge::EcamWindowSize, pciEcamWindow);

        std::uint8_t nextPciDevice = 1;

        // One request virtqueue per guest CPU lets the guest spread I/O across cores;
        // every disk shares the BlockPool that runs the actual transfers in parallel.
        BlockPool blockPool;
        const auto requestQueues = static_cast<std::uint16_t>(std::max<std::uint32_t>(config.machine.cpuCount, 1));

        std::vector<std::unique_ptr<VirtioScsi>> disks;
        disks.reserve(config.disks.size());
        for (const DiskConfig& diskConfig : config.disks) {
            const std::uint32_t blockSize = diskConfig.cdrom ? 2048 : 512;
            auto backing = createBlockDevice(diskConfig.path, diskConfig.readOnly, blockSize);
            auto disk = std::make_unique<VirtioScsi>(std::move(backing), blockPool, requestQueues, diskConfig.cdrom,
                machine.guestRam(), machine.msiController(), machine.eventController());
            pciHostBridge.addDevice(0, allocatePciDevice(nextPciDevice), 0, *disk);
            disks.push_back(std::move(disk));
        }

        std::unique_ptr<VirtioNet> net;
        if (config.network.enabled) {
            // Request one virtqueue pair and backend queue per guest CPU (capped); a
            // multiqueue TAP may return fewer queues if it is not multiqueue-capable.
            const auto desiredPairs = static_cast<std::uint16_t>(
                std::min<std::uint32_t>(std::max<std::uint32_t>(config.machine.cpuCount, 1), VirtioNet::MaxQueuePairs));
            std::vector<std::unique_ptr<NetworkBackend>> backends;
            if (config.network.mode == NetworkMode::Tap) {
                backends = createTapNetworkBackends(config.network.tapName, desiredPairs);
            } else {
                UserspaceNetworkConfig userConfig;
                if (config.network.userDns)
                    userConfig.dnsServer = *config.network.userDns;
                backends = createUserspaceNetworkBackends(userConfig, desiredPairs);
            }
            const auto netQueuePairs = static_cast<std::uint16_t>(backends.size());
            net = std::make_unique<VirtioNet>(
                std::move(backends), netQueuePairs, machine.guestRam(), machine.msiController(),
                machine.eventController(), config.network.vhostOffload, config.network.mac);
            pciHostBridge.addDevice(0, allocatePciDevice(nextPciDevice), 0, *net);
        }

        const std::string_view bootName = config.bootKind == BootKind::Kernel ? "kernel" : "firmware";
        logInfo("PVH-booting {} on the {} backend with {} MiB of RAM and {} vCPU{}",
            bootName, machine.hypervisorName(), config.machine.memorySizeBytes >> 20,
            config.machine.cpuCount, config.machine.cpuCount == 1 ? "" : "s");
        machine.run();
        net.reset();
        blockPool.drain();
        disks.clear();
        serialPorts.clear();
    }

    logInfo("guest halted");
    return EXIT_SUCCESS;
}

} // namespace

int main(int argc, char** argv)
{
    try {
        const std::string_view program = argc > 0 ? argv[0] : "tinyvmm";
        const std::span<char*> arguments(argv, static_cast<std::size_t>(argc));
        const CommandLine command = parseCommandLine(program, arguments);

        if (command.showHelp) {
            printUsage(program);
            return EXIT_SUCCESS;
        }

        VmConfig config = loadConfig(command.configPath);
        if (command.checkConfig) {
            emitConfigWarnings(config);
            logInfo("config ok: {}", command.configPath.string());
            return EXIT_SUCCESS;
        }

        const ScopedLoggerConfig logger { runtimeLoggerConfig(config.logging) };
        emitConfigWarnings(config);
        return runVirtualMachine(std::move(config));
    } catch (const std::exception& error) {
        logError("fatal: {}", error.what());
        return EXIT_FAILURE;
    }
}
