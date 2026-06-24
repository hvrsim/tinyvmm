#include "core/Machine.h"

#include "core/BootProtocol.h"
#include "core/IoDevice.h"
#include "core/PciDevice.h"
#include "core/PvhImage.h"
#include "core/Vcpu.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <stdexcept>

namespace tinyvmm {

namespace {
    constexpr std::uint64_t OneMiB = 0x100000ull;
    constexpr std::uint64_t FourGiB = 0x100000000ull;
    constexpr std::size_t MaxIsaBiosSize = 128 * 1024;

    // Low-memory layout for the PVH boot-info structures the VMM hands the guest.
    // These sit well below the typical >=1MiB load address of PVH payloads.
    constexpr std::uint64_t PvhStartInfoAddress = 0x6000;
    constexpr std::uint64_t PvhModlistAddress = 0x6800;
    constexpr std::uint64_t PvhMemmapAddress = 0x7000;
    constexpr std::uint64_t PvhCmdlineAddress = 0x8000;
    constexpr std::size_t PvhCmdlineMaxLength = 0x800;
    constexpr std::uint64_t AcpiRegionAddress = 0x9000;
    constexpr std::uint64_t AcpiRegionSize = 0x1000;
    constexpr std::uint64_t AcpiRsdpAddress = AcpiRegionAddress;
    constexpr std::uint64_t AcpiXsdtAddress = AcpiRegionAddress + 0x100;
    constexpr std::uint64_t AcpiMcfgAddress = AcpiRegionAddress + 0x200;

#pragma pack(push, 1)
    struct AcpiTableHeader {
        char signature[4];
        std::uint32_t length;
        std::uint8_t revision;
        std::uint8_t checksum;
        char oemId[6];
        char oemTableId[8];
        std::uint32_t oemRevision;
        std::uint32_t creatorId;
        std::uint32_t creatorRevision;
    };

    struct AcpiRsdp {
        char signature[8];
        std::uint8_t checksum;
        char oemId[6];
        std::uint8_t revision;
        std::uint32_t rsdtAddress;
        std::uint32_t length;
        std::uint64_t xsdtAddress;
        std::uint8_t extendedChecksum;
        std::uint8_t reserved[3];
    };

    struct AcpiXsdt {
        AcpiTableHeader header;
        std::uint64_t entries[1];
    };

    struct AcpiMcfgAllocation {
        std::uint64_t baseAddress;
        std::uint16_t pciSegmentGroup;
        std::uint8_t startBus;
        std::uint8_t endBus;
        std::uint32_t reserved;
    };

    struct AcpiMcfg {
        AcpiTableHeader header;
        std::uint64_t reserved;
        AcpiMcfgAllocation allocations[1];
    };
#pragma pack(pop)

    static_assert(sizeof(AcpiTableHeader) == 36, "ACPI SDT header ABI");
    static_assert(sizeof(AcpiRsdp) == 36, "ACPI 2.0 RSDP ABI");
    static_assert(sizeof(AcpiXsdt) == 44, "ACPI XSDT ABI");
    static_assert(sizeof(AcpiMcfgAllocation) == 16, "ACPI MCFG allocation ABI");
    static_assert(sizeof(AcpiMcfg) == 60, "ACPI MCFG ABI");

    void fillAcpiHeader(AcpiTableHeader& header, const char (&signature)[5], std::uint32_t length, std::uint8_t revision)
    {
        std::memcpy(header.signature, signature, 4);
        header.length = length;
        header.revision = revision;
        std::memcpy(header.oemId, "TVMM  ", 6);
        std::memcpy(header.oemTableId, "TINYVMM ", 8);
        header.oemRevision = 1;
        header.creatorId = 0x4d4d5654; // "TVMM".
        header.creatorRevision = 1;
    }

    std::uint8_t acpiChecksum(std::span<const std::uint8_t> bytes)
    {
        std::uint8_t sum = 0;
        for (std::uint8_t byte : bytes)
            sum = static_cast<std::uint8_t>(sum + byte);
        return static_cast<std::uint8_t>(0 - sum);
    }

    template <typename T>
    void setAcpiTableChecksum(T& table)
    {
        table.header.checksum = 0;
        auto bytes = std::as_bytes(std::span<T>(&table, 1));
        table.header.checksum = acpiChecksum({ reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size() });
    }

    void setRsdpChecksums(AcpiRsdp& rsdp)
    {
        rsdp.checksum = 0;
        rsdp.extendedChecksum = 0;
        auto bytes = std::as_bytes(std::span<AcpiRsdp>(&rsdp, 1));
        const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
        rsdp.checksum = acpiChecksum({ data, 20 });
        rsdp.extendedChecksum = acpiChecksum({ data, bytes.size() });
    }

    void writeAcpiTables(GuestMemory& memory)
    {
        if (memory.size() < AcpiRegionAddress + AcpiRegionSize)
            throw std::runtime_error("guest memory is too small for ACPI tables");

        AcpiMcfg mcfg {};
        fillAcpiHeader(mcfg.header, "MCFG", sizeof(mcfg), 1);
        mcfg.allocations[0] = {
            .baseAddress = PciEcamBase,
            .pciSegmentGroup = 0,
            .startBus = 0,
            .endBus = 255,
            .reserved = 0,
        };
        setAcpiTableChecksum(mcfg);

        AcpiXsdt xsdt {};
        fillAcpiHeader(xsdt.header, "XSDT", sizeof(xsdt), 1);
        xsdt.entries[0] = AcpiMcfgAddress;
        setAcpiTableChecksum(xsdt);

        AcpiRsdp rsdp {};
        std::memcpy(rsdp.signature, "RSD PTR ", 8);
        std::memcpy(rsdp.oemId, "TVMM  ", 6);
        rsdp.revision = 2;
        rsdp.length = sizeof(AcpiRsdp);
        rsdp.xsdtAddress = AcpiXsdtAddress;
        setRsdpChecksums(rsdp);

        std::uint8_t* ram = memory.hostData();
        std::memcpy(ram + AcpiRsdpAddress, &rsdp, sizeof(rsdp));
        std::memcpy(ram + AcpiXsdtAddress, &xsdt, sizeof(xsdt));
        std::memcpy(ram + AcpiMcfgAddress, &mcfg, sizeof(mcfg));
    }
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

    image.loadInto(m_memory);

    writeAcpiTables(m_memory);

    // Build the e820 memory map: low RAM, the ACPI page, more low RAM, the legacy
    // hole, then RAM up to the top (capped at 4GiB for now).
    const std::uint64_t ramTop = std::min<std::uint64_t>(m_memory.size(), FourGiB);
    std::array<HvmMemmapTableEntry, 5> memmap {};
    std::uint32_t entries = 0;
    memmap[entries++] = { 0, AcpiRegionAddress, static_cast<std::uint32_t>(MemmapType::Ram), 0 };
    memmap[entries++] = { AcpiRegionAddress, AcpiRegionSize, static_cast<std::uint32_t>(MemmapType::AcpiReclaimable), 0 };
    memmap[entries++] = { AcpiRegionAddress + AcpiRegionSize, 0xa0000 - (AcpiRegionAddress + AcpiRegionSize), static_cast<std::uint32_t>(MemmapType::Ram), 0 };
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
