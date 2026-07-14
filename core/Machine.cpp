#include "core/Machine.h"

#include "core/Device.h"
#include "core/PciDevice.h"
#include "core/PvhImage.h"
#include "core/acpi/AcpiTables.h"
#include "platform/Vcpu.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <exception>
#include <mutex>
#include <span>
#include <stdexcept>
#include <thread>
#include <vector>

namespace tinyvmm {

namespace {
    constexpr std::uint64_t OneMiB = 0x100000ull;
    constexpr std::uint64_t FourGiB = 0x100000000ull;
    constexpr std::size_t MaxIsaBiosSize = 128 * 1024;

    // Low-memory layout for the PVH boot-info structures the VMM hands the guest.
    // These sit well below the typical >=1MiB load address of PVH payloads.
    constexpr std::uint64_t BootGdtAddress = 0x500;
    constexpr std::uint64_t BootIdtAddress = 0x520;
    constexpr std::uint64_t PvhStartInfoAddress = 0x6000;
    constexpr std::uint64_t PvhModlistAddress = 0x6800;
    constexpr std::uint64_t PvhMemmapAddress = 0x7000;
    constexpr std::uint64_t PvhCmdlineAddress = 0x20000;
    constexpr std::size_t PvhCmdlineMaxLength = 0x10000;
    constexpr std::uint64_t PvhBootDataEnd = PvhCmdlineAddress + PvhCmdlineMaxLength;

    constexpr std::array<std::uint64_t, 4> CloudHvBootGdt {
        0,
        0x00cf9b000000ffffull,
        0x00cf93000000ffffull,
        0x00008b0000000067ull,
    };
} // namespace

Machine::Machine(const MachineConfig& config)
    : m_memory(config.memorySizeBytes)
    , m_serialPorts(config.serialPorts)
    , m_cpuCount(config.cpuCount)
{
    if (m_cpuCount == 0 || m_cpuCount > MaxVcpuCount)
        throw std::invalid_argument("MachineConfig.cpuCount is out of range");

    m_vcpuConfig.bootMode = config.bootMode;
    m_vcpuConfig.cpuCount = m_cpuCount;

    m_hypervisor = createHostHypervisor(m_cpuCount);

    if (config.enableInterruptController)
        m_hypervisor->createInterruptController();

    mapGuestRam();

    if (!config.firmwarePath.empty()) {
        m_firmware.emplace(config.firmwarePath);
        mapFirmware();
    }

    if (!config.kernelPath.empty())
        loadPvhKernel(config.kernelPath, config.initrdPath, config.commandLine);
}

// Maps guest RAM as a single writable region starting at guest physical 0.
void Machine::mapGuestRam()
{
    m_hypervisor->mapMemory(m_memory.region());
}

// Loads firmware following QEMU's x86_bios_rom_init geometry (hw/i386/x86-common.c):
// the full image is mapped read-only at the top of the 32-bit address space so the
// reset vector at 0xFFFFFFF0 executes from it, and the last <=128KiB is placed just
// below 1MiB (1MiB - isa_bios_size), where the 16-bit reset code jumps.
//
// QEMU exposes that low window as a ROM alias and relies on SeaBIOS using the
// i440FX PAM registers (make_bios_writable) to shadow it into RAM. We do not model
// PAM, so we instead copy the firmware into ordinary writable RAM there, letting the
// BIOS store its F-segment variables directly.
void Machine::mapFirmware()
{
    const std::size_t firmwareSize = m_firmware->size();
    const std::size_t isaBiosSize = std::min(firmwareSize, MaxIsaBiosSize);
    const std::uint64_t isaBiosBase = OneMiB - isaBiosSize;
    std::uint8_t* firmware = m_firmware->hostData();

    if (isaBiosBase + isaBiosSize <= m_memory.size()) {
        std::memcpy(m_memory.hostData() + isaBiosBase,
            firmware + (firmwareSize - isaBiosSize), isaBiosSize);
    }

    m_hypervisor->mapMemory({ FourGiB - firmwareSize, firmware, firmwareSize, true });
}

// Direct-boots a PVH ELF (kernel or firmware such as CloudHv OVMF). The image is
// loaded at its physical addresses and the VMM hands it an hvm_start_info struct
// (with an e820 memory map and any initramfs module) via %ebx, per the PVH boot
// protocol. This replaces QEMU's fw_cfg entirely.
void Machine::loadPvhKernel(const std::string& path, const std::string& initrdPath, const std::string& commandLine)
{
    m_kernel.emplace(path);
    PvhImage image({ m_kernel->hostData(), m_kernel->size() });
    if (!image.isPvh())
        throw std::runtime_error("image does not expose a PVH entry point: " + path);

    const std::uint64_t requiredLowMemory = commandLine.empty()
        ? AcpiRegionAddress + AcpiRegionSize
        : PvhBootDataEnd;
    if (m_memory.size() < requiredLowMemory)
        throw std::runtime_error("guest RAM is too small for PVH boot structures");

    image.loadInto(m_memory);

    writeAcpiTables(m_memory, m_serialPorts, m_cpuCount);

    // Build the e820 memory map: low RAM, the ACPI page, more low RAM, the legacy
    // hole, then RAM up to the top (capped at 4GiB for now). The ECAM window is
    // marked reserved so the guest accepts it as PCIe extended config space
    // (Linux's early mmconfig check requires an E820 reservation).
    const std::uint64_t ramTop = std::min<std::uint64_t>(m_memory.size(), FourGiB);
    std::array<HvmMemmapTableEntry, 6> memmap {};
    std::uint32_t entries = 0;
    memmap[entries++] = { 0, AcpiRegionAddress, static_cast<std::uint32_t>(MemmapType::Ram), 0 };
    memmap[entries++] = { AcpiRegionAddress, AcpiRegionSize, static_cast<std::uint32_t>(MemmapType::AcpiReclaimable), 0 };
    memmap[entries++] = { AcpiRegionAddress + AcpiRegionSize, 0xa0000 - (AcpiRegionAddress + AcpiRegionSize), static_cast<std::uint32_t>(MemmapType::Ram), 0 };
    memmap[entries++] = { 0xa0000, OneMiB - 0xa0000, static_cast<std::uint32_t>(MemmapType::Reserved), 0 };
    if (ramTop > OneMiB)
        memmap[entries++] = { OneMiB, ramTop - OneMiB, static_cast<std::uint32_t>(MemmapType::Ram), 0 };
    memmap[entries++] = { PciEcamBase, PciEcamWindowSize, static_cast<std::uint32_t>(MemmapType::Reserved), 0 };

    std::uint8_t* ram = m_memory.hostData();
    std::memcpy(ram + BootGdtAddress, CloudHvBootGdt.data(), CloudHvBootGdt.size() * sizeof(CloudHvBootGdt[0]));
    std::uint64_t bootIdt = 0;
    std::memcpy(ram + BootIdtAddress, &bootIdt, sizeof(bootIdt));
    std::memcpy(ram + PvhMemmapAddress, memmap.data(), entries * sizeof(HvmMemmapTableEntry));

    std::uint64_t cmdlineAddress = 0;
    if (!commandLine.empty()) {
        const std::size_t length = std::min(commandLine.size(), PvhCmdlineMaxLength - 1);
        std::memcpy(ram + PvhCmdlineAddress, commandLine.data(), length);
        ram[PvhCmdlineAddress + length] = '\0';
        cmdlineAddress = PvhCmdlineAddress;
    }

    // Load an optional initramfs as a PVH boot module. Following QEMU's
    // x86_load_linux (hw/i386/x86-common.c), the image is placed as high as
    // possible in RAM below 4GiB and page-aligned, clear of the loaded kernel.
    std::uint32_t moduleCount = 0;
    std::uint64_t modlistAddress = 0;
    if (!initrdPath.empty()) {
        m_initrd.emplace(initrdPath);
        const std::uint64_t initrdSize = m_initrd->size();
        if (initrdSize == 0 || initrdSize > ramTop)
            throw std::runtime_error("initrd does not fit in guest RAM: " + initrdPath);

        const std::uint64_t initrdAddress = (ramTop - initrdSize) & ~std::uint64_t { 0xfff };
        if (initrdAddress < image.highestLoadAddress())
            throw std::runtime_error("initrd overlaps the kernel image: " + initrdPath);

        std::memcpy(ram + initrdAddress, m_initrd->hostData(), initrdSize);

        HvmModlistEntry module {};
        module.paddr = initrdAddress;
        module.size = initrdSize;
        std::memcpy(ram + PvhModlistAddress, &module, sizeof(module));
        moduleCount = 1;
        modlistAddress = PvhModlistAddress;
    }

    HvmStartInfo startInfo {};
    startInfo.magic = HvmStartMagic;
    startInfo.version = HvmStartInfoVersion;
    startInfo.nrModules = moduleCount;
    startInfo.modlistPaddr = modlistAddress;
    startInfo.cmdlinePaddr = cmdlineAddress;
    startInfo.rsdpPaddr = AcpiRsdpAddress;
    startInfo.memmapPaddr = PvhMemmapAddress;
    startInfo.memmapEntries = entries;
    std::memcpy(ram + PvhStartInfoAddress, &startInfo, sizeof(startInfo));

    m_vcpuConfig.bootMode = CpuBootMode::Pvh32;
    m_vcpuConfig.entryPoint = image.entryPoint();
    m_vcpuConfig.bootInfoAddress = PvhStartInfoAddress;
}

void Machine::addIoDevice(std::uint16_t firstPort, std::uint16_t lastPort, IoDevice& device)
{
    m_deviceBus.registerIoDevice(firstPort, lastPort, device);
}

void Machine::addMmioDevice(std::uint64_t base, std::uint64_t size, MmioDevice& device)
{
    m_deviceBus.registerMmioDevice(base, size, device);
}

void Machine::attachConsole(Console& console)
{
    m_consoleHost.registerConsole(console);
}

void Machine::loadImage(std::span<const std::uint8_t> image, std::uint64_t guestAddress)
{
    if (guestAddress > m_memory.size() || image.size() > m_memory.size() - guestAddress)
        throw std::out_of_range("guest image does not fit in physical memory");

    std::memcpy(m_memory.hostData() + guestAddress, image.data(), image.size());
}

void Machine::run()
{
    m_deviceBus.freeze();

    std::vector<std::unique_ptr<Vcpu>> vcpus;
    vcpus.reserve(m_cpuCount);
    for (std::uint32_t id = 0; id < m_cpuCount; ++id)
        vcpus.push_back(m_hypervisor->createVcpu(id, m_deviceBus, m_vcpuConfig));

    std::atomic_bool stopRequested { false };
    auto requestStopAll = [&] {
        if (stopRequested.exchange(true, std::memory_order_acq_rel))
            return;
        for (const auto& vcpu : vcpus)
            vcpu->requestStop();
    };

    m_consoleHost.setQuitHandler(requestStopAll);

    std::exception_ptr firstException;
    std::mutex exceptionMutex;
    auto rememberException = [&] {
        std::lock_guard lock(exceptionMutex);
        if (!firstException)
            firstException = std::current_exception();
    };

    // The console event loop runs alongside the vCPUs and is always stopped (and
    // the terminal restored) before run() returns, even if the guest faults.
    m_consoleHost.start();
    struct ConsoleHostGuard {
        ConsoleHost& host;
        ~ConsoleHostGuard()
        {
            host.stop();
            host.setQuitHandler({});
        }
    } guard { m_consoleHost };

    std::vector<std::thread> threads;
    threads.reserve(vcpus.size());
    struct VcpuThreadGuard {
        std::vector<std::unique_ptr<Vcpu>>& vcpus;
        std::vector<std::thread>& threads;
        bool joined { false };

        ~VcpuThreadGuard()
        {
            if (!joined) {
                for (const auto& vcpu : vcpus)
                    vcpu->requestStop();
            }
            for (std::thread& thread : threads) {
                if (thread.joinable())
                    thread.join();
            }
        }
    } threadGuard { vcpus, threads };

    for (std::size_t index = 0; index < vcpus.size(); ++index) {
        threads.emplace_back([&, index] {
            try {
                vcpus[index]->run();
                if (index == 0)
                    requestStopAll();
            } catch (const GuestExitRequested&) {
                requestStopAll();
            } catch (...) {
                rememberException();
                requestStopAll();
            }
        });
    }

    for (std::thread& thread : threads) {
        if (thread.joinable())
            thread.join();
    }
    threadGuard.joined = true;

    if (firstException)
        std::rethrow_exception(firstException);
}

} // namespace tinyvmm
