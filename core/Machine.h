#pragma once

#include "core/ConsoleHost.h"
#include "core/GuestIoRouter.h"
#include "core/GuestMemory.h"
#include "core/IoBus.h"
#include "core/MappedFile.h"
#include "core/MmioBus.h"
#include "core/SerialPort.h"
#include "platform/Hypervisor.h"
#include "platform/Vcpu.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace tinyvmm {

class Console;
class IoDevice;
class LegacyInterruptController;
class MmioDevice;

struct MachineConfig {
    std::size_t memorySizeBytes { 64ull * 1024 * 1024 };
    std::uint32_t cpuCount { 1 };
    std::string firmwarePath {}; // Empty means no firmware (run a loaded image).
    std::string kernelPath {}; // PVH ELF kernel/firmware to direct-boot.
    std::string initrdPath {}; // Optional initramfs for a PVH kernel boot.
    std::string commandLine {}; // Kernel command line (PVH boot).
    bool enableInterruptController { false };
    CpuBootMode bootMode { CpuBootMode::FlatRealMode };
    std::array<bool, X86SerialPortCount> serialPorts { DefaultSerialPorts };
};

// Owns the guest's memory, optional firmware, I/O bus, and acceleration backend,
// and ties them together into a runnable virtual machine.
class Machine {
public:
    explicit Machine(const MachineConfig& config);

    void addIoDevice(std::uint16_t firstPort, std::uint16_t lastPort, IoDevice& device);
    void addMmioDevice(std::uint64_t base, std::uint64_t size, MmioDevice& device);
    void attachConsole(Console& console);
    void loadImage(std::span<const std::uint8_t> image, std::uint64_t guestAddress);
    void run();

    [[nodiscard]] std::string_view hypervisorName() const { return m_hypervisor->name(); }
    [[nodiscard]] std::span<std::uint8_t> guestRam() const { return m_memory.bytes(); }
    [[nodiscard]] MsiController* msiController() const { return m_hypervisor->msiController(); }
    [[nodiscard]] LegacyInterruptController* legacyInterruptController() const { return m_hypervisor->legacyInterruptController(); }

private:
    void mapGuestRam();
    void mapFirmware();
    void loadPvhKernel(const std::string& path, const std::string& initrdPath, const std::string& commandLine);

    GuestMemory m_memory;
    std::array<bool, X86SerialPortCount> m_serialPorts { DefaultSerialPorts };
    IoBus m_ioBus;
    MmioBus m_mmioBus;
    GuestIoRouter m_ioRouter { m_ioBus, m_mmioBus };
    ConsoleHost m_consoleHost;
    std::optional<MappedFile> m_firmware;
    std::optional<MappedFile> m_kernel;
    std::optional<MappedFile> m_initrd;
    std::unique_ptr<Hypervisor> m_hypervisor;
    VcpuConfig m_vcpuConfig;
    std::uint32_t m_cpuCount { 1 };
};

} // namespace tinyvmm
