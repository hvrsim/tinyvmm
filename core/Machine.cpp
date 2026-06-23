#include "core/Machine.h"

#include "core/BootProtocol.h"
#include "core/IoDevice.h"
#include "core/PvhImage.h"
#include "core/Vcpu.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <stdexcept>

namespace tinyvmm {

namespace {
constexpr std::uint64_t OneMiB = 0x100000ull;
constexpr std::uint64_t FourGiB = 0x100000000ull;
constexpr std::size_t MaxIsaBiosSize = 128 * 1024;

// Low-memory layout for the PVH boot-info structures the VMM hands the guest.
// These sit well below the typical >=1MiB load address of PVH payloads.
constexpr std::uint64_t PvhStartInfoAddress = 0x6000;
constexpr std::uint64_t PvhMemmapAddress = 0x7000;
constexpr std::uint64_t PvhCmdlineAddress = 0x8000;
constexpr std::size_t PvhCmdlineMaxLength = 0x800;
} // namespace

Machine::Machine(const MachineConfig& config)
    : m_memory(config.memorySizeBytes)
{
    m_vcpuConfig.bootMode = config.bootMode;

    m_hypervisor = createHostHypervisor();

    if (config.enableInterruptController)
        m_hypervisor->createInterruptController();

    mapGuestRam();

    if (!config.firmwarePath.empty()) {
        m_firmware.emplace(config.firmwarePath);
        mapFirmware();
    }

    if (!config.kernelPath.empty())
        loadPvhKernel(config.kernelPath, config.commandLine);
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
// (with an e820 memory map) via %ebx, per the PVH boot protocol. This replaces
// QEMU's fw_cfg entirely.
void Machine::loadPvhKernel(const std::string& path, const std::string& commandLine)
{
    m_kernel.emplace(path);
    PvhImage image({ m_kernel->hostData(), m_kernel->size() });
    if (!image.isPvh())
        throw std::runtime_error("image does not expose a PVH entry point: " + path);

    image.loadInto(m_memory);

    // Build the e820 memory map: low RAM, the legacy hole, then RAM up to the top
    // (capped at 4GiB for now).
    const std::uint64_t ramTop = std::min<std::uint64_t>(m_memory.size(), FourGiB);
    std::array<HvmMemmapTableEntry, 3> memmap {};
    std::uint32_t entries = 0;
    memmap[entries++] = { 0, 0xa0000, static_cast<std::uint32_t>(MemmapType::Ram), 0 };
    memmap[entries++] = { 0xa0000, OneMiB - 0xa0000, static_cast<std::uint32_t>(MemmapType::Reserved), 0 };
    if (ramTop > OneMiB)
        memmap[entries++] = { OneMiB, ramTop - OneMiB, static_cast<std::uint32_t>(MemmapType::Ram), 0 };

    std::uint8_t* ram = m_memory.hostData();
    std::memcpy(ram + PvhMemmapAddress, memmap.data(), entries * sizeof(HvmMemmapTableEntry));

    std::uint64_t cmdlineAddress = 0;
    if (!commandLine.empty()) {
        const std::size_t length = std::min(commandLine.size(), PvhCmdlineMaxLength - 1);
        std::memcpy(ram + PvhCmdlineAddress, commandLine.data(), length);
        ram[PvhCmdlineAddress + length] = '\0';
        cmdlineAddress = PvhCmdlineAddress;
    }

    HvmStartInfo startInfo {};
    startInfo.magic = HvmStartMagic;
    startInfo.version = HvmStartInfoVersion;
    startInfo.cmdlinePaddr = cmdlineAddress;
    startInfo.memmapPaddr = PvhMemmapAddress;
    startInfo.memmapEntries = entries;
    std::memcpy(ram + PvhStartInfoAddress, &startInfo, sizeof(startInfo));

    m_vcpuConfig.bootMode = CpuBootMode::Pvh32;
    m_vcpuConfig.entryPoint = image.entryPoint();
    m_vcpuConfig.bootInfoAddress = PvhStartInfoAddress;
}

void Machine::addIoDevice(std::uint16_t firstPort, std::uint16_t lastPort, IoDevice& device)
{
    m_ioBus.registerDevice(firstPort, lastPort, device);
}

void Machine::addMmioDevice(std::uint64_t base, std::uint64_t size, MmioDevice& device)
{
    m_mmioBus.registerDevice(base, size, device);
}

void Machine::loadImage(std::span<const std::uint8_t> image, std::uint64_t guestAddress)
{
    if (guestAddress > m_memory.size() || image.size() > m_memory.size() - guestAddress)
        throw std::out_of_range("guest image does not fit in physical memory");

    std::memcpy(m_memory.hostData() + guestAddress, image.data(), image.size());
}

void Machine::run()
{
    std::unique_ptr<Vcpu> vcpu = m_hypervisor->createVcpu(m_ioBus, m_mmioBus, m_vcpuConfig);
    vcpu->run();
}

} // namespace tinyvmm
