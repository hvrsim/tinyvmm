#include "core/Machine.h"

#include "core/AcpiPlatform.h"
#include "core/Aml.h"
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
    constexpr std::uint64_t AcpiRegionAddress = 0x9000;
    constexpr std::uint64_t AcpiRegionSize = 0x1000;
    constexpr std::uint64_t AcpiRsdpAddress = AcpiRegionAddress;
    constexpr std::uint64_t AcpiXsdtAddress = AcpiRegionAddress + 0x100;
    constexpr std::uint64_t AcpiFadtAddress = AcpiRegionAddress + 0x200;
    constexpr std::uint64_t AcpiMadtAddress = AcpiRegionAddress + 0x400;
    constexpr std::uint64_t AcpiMcfgAddress = AcpiRegionAddress + 0x500;
    constexpr std::uint64_t AcpiDsdtAddress = AcpiRegionAddress + 0x600;

    constexpr std::uint64_t LocalApicAddress = 0xfee00000;
    constexpr std::uint64_t IoApicAddress = 0xfec00000;

    constexpr std::array<std::uint64_t, 4> CloudHvBootGdt {
        0,
        0x00cf9b000000ffffull,
        0x00cf93000000ffffull,
        0x00008b0000000067ull,
    };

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
        std::uint64_t entries[3];
    };

    struct AcpiMadt {
        AcpiTableHeader header;
        std::uint32_t localApicAddress;
        std::uint32_t flags;
        // Processor Local APIC (type 0).
        std::uint8_t lapicType;
        std::uint8_t lapicLength;
        std::uint8_t lapicProcessorId;
        std::uint8_t lapicApicId;
        std::uint32_t lapicFlags;
        // I/O APIC (type 1).
        std::uint8_t ioapicType;
        std::uint8_t ioapicLength;
        std::uint8_t ioapicId;
        std::uint8_t ioapicReserved;
        std::uint32_t ioapicAddress;
        std::uint32_t ioapicGsiBase;
        // Interrupt Source Override (type 2): ISA IRQ0 -> GSI 2.
        std::uint8_t isoType;
        std::uint8_t isoLength;
        std::uint8_t isoBus;
        std::uint8_t isoSource;
        std::uint32_t isoGsi;
        std::uint16_t isoFlags;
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
    static_assert(sizeof(AcpiXsdt) == 60, "ACPI XSDT ABI");
    static_assert(sizeof(AcpiMadt) == 74, "ACPI MADT ABI");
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

    void putLeBytes(std::uint8_t* destination, std::uint64_t value, std::size_t count)
    {
        for (std::size_t i = 0; i < count; ++i)
            destination[i] = static_cast<std::uint8_t>(value >> (8 * i));
    }

    void writeIoGas(std::uint8_t* destination, std::uint16_t port, std::uint8_t bitWidth, std::uint8_t accessSize)
    {
        destination[0] = 1; // Address space: System I/O.
        destination[1] = bitWidth;
        destination[2] = 0; // Register bit offset.
        destination[3] = accessSize;
        putLeBytes(destination + 4, port, 8);
    }

    // Writes a Generic Address Structure for an 8-bit System I/O register.
    void writeIoGas(std::uint8_t* destination, std::uint16_t port)
    {
        writeIoGas(destination, port, 8, 1);
    }

    // Sets the checksum byte (offset 9) of a standard ACPI table built in place.
    void finalizeRawTable(std::span<std::uint8_t> table)
    {
        table[9] = 0;
        table[9] = acpiChecksum({ table.data(), table.size() });
    }

    // A hardware-reduced ACPI 6.3 FADT (FACP), following cloud-hypervisor /
    // Firecracker: HW_REDUCED_ACPI, sleep control/status and reset registers, and
    // X_DSDT pointing at the DSDT. The PM timer is advertised in both legacy and
    // extended FADT fields, as QEMU does, so Linux has a stable calibration clock.
    // IAPC_BOOT_ARCH leaves the CMOS RTC marked present so the guest binds its
    // real-time clock.
    std::array<std::uint8_t, 276> buildFadt()
    {
        std::array<std::uint8_t, 276> fadt {};
        std::uint8_t* f = fadt.data();
        std::memcpy(f, "FACP", 4);
        putLeBytes(f + 4, fadt.size(), 4); // Length.
        f[8] = 6; // Major version (ACPI 6.x).
        std::memcpy(f + 10, "TVMM  ", 6); // OEM ID.
        std::memcpy(f + 16, "TINYVMM ", 8); // OEM Table ID.
        putLeBytes(f + 24, 1, 4); // OEM revision.
        std::memcpy(f + 28, "TVMM", 4); // Creator ID.
        putLeBytes(f + 32, 1, 4); // Creator revision.
        putLeBytes(f + 40, AcpiDsdtAddress, 4); // DSDT (32-bit).
        putLeBytes(f + 76, AcpiPmTimerPort, 4); // PM_TMR_BLK.
        f[91] = 4; // PM_TMR_LEN.
        f[108] = 0x32; // RTC century register index.
        putLeBytes(f + 109, 0x0001, 2); // IAPC_BOOT_ARCH: legacy devices present, RTC present.
        putLeBytes(f + 112, (1u << 20) | (1u << 10), 4); // HW_REDUCED_ACPI | RESET_REG_SUP.
        writeIoGas(f + 116, AcpiPmResetPort); // RESET_REG.
        f[128] = AcpiPmResetValue; // RESET_VALUE.
        f[131] = 3; // FADT minor version (ACPI 6.3).
        putLeBytes(f + 140, AcpiDsdtAddress, 8); // X_DSDT.
        writeIoGas(f + 208, AcpiPmTimerPort, 32, 3); // X_PM_TMR_BLK.
        writeIoGas(f + 244, AcpiPmSleepControlPort); // SLEEP_CONTROL_REG.
        writeIoGas(f + 256, AcpiPmSleepStatusPort); // SLEEP_STATUS_REG.
        std::memcpy(f + 268, "TINYVMM", 7); // Hypervisor Vendor Identity.
        finalizeRawTable(fadt);
        return fadt;
    }

    // The DSDT: a PCI host bridge (PNP0A08/PNP0A03) describing the bus, ECAM,
    // and MMIO/I/O windows, the COM1 UART (PNP0501), the CMOS RTC (PNP0B00),
    // and the \_S5 soft-off package.
    std::vector<std::uint8_t> buildDsdt()
    {
        AmlBuilder dsdt;

        AmlBuilder pci0;
        pci0.nameEisaId("_HID", "PNP0A08");
        pci0.nameEisaId("_CID", "PNP0A03");
        pci0.nameInteger("_ADR", 0);
        pci0.nameInteger("_SEG", 0);
        pci0.nameInteger("_UID", 0);
        pci0.nameInteger("_BBN", 0);
        pci0.nameInteger("_CCA", 1);
        AmlBuilder crs;
        crs.wordBusNumber(0x00, 0x00);
        crs.ioPort(0xcf8, 0xcf8, 1, 8);
        crs.memory32Fixed(true, static_cast<std::uint32_t>(PciEcamBase), static_cast<std::uint32_t>(PciEcamWindowSize));
        crs.dwordMemory(static_cast<std::uint32_t>(PciMmioWindowBase),
            static_cast<std::uint32_t>(PciMmioWindowBase + PciMmioWindowSize - 1));
        crs.wordIo(0x0000, 0x0cf7);
        crs.wordIo(0x0d00, 0xffff);
        pci0.nameResourceTemplate("_CRS", crs);
        dsdt.device("\\_SB_.PCI0", pci0);

        AmlBuilder rtc;
        rtc.nameEisaId("_HID", "PNP0B00");
        AmlBuilder rtcCrs;
        rtcCrs.ioPort(0x70, 0x70, 1, 2);
        rtc.nameResourceTemplate("_CRS", rtcCrs);
        dsdt.device("\\_SB_.RTC0", rtc);

        AmlBuilder com1;
        com1.nameEisaId("_HID", "PNP0501");
        com1.nameInteger("_UID", 0);
        com1.nameInteger("_STA", 0x0f);
        AmlBuilder com1Crs;
        com1Crs.ioPort(0x3f8, 0x3ff, 8, 8);
        com1Crs.irqNoFlags(4);
        com1.nameResourceTemplate("_CRS", com1Crs);
        dsdt.device("\\_SB_.COM1", com1);

        // Motherboard resources: reserve the ECAM window so the guest accepts it
        // as PCIe extended configuration space. Linux only treats MMCONFIG as
        // usable when it is claimed by a PNP0C01/PNP0C02 device (or E820).
        AmlBuilder mbrd;
        mbrd.nameEisaId("_HID", "PNP0C02");
        mbrd.nameInteger("_UID", 0);
        AmlBuilder mbrdCrs;
        mbrdCrs.memory32Fixed(true, static_cast<std::uint32_t>(PciEcamBase), static_cast<std::uint32_t>(PciEcamWindowSize));
        mbrd.nameResourceTemplate("_CRS", mbrdCrs);
        dsdt.device("\\_SB_.MBRD", mbrd);

        const std::array<std::uint64_t, 4> s5 { AcpiS5SleepType, AcpiS5SleepType, 0, 0 };
        dsdt.namePackage("\\_S5_", s5);

        const std::span<const std::uint8_t> body = dsdt.bytes();
        AcpiTableHeader header {};
        fillAcpiHeader(header, "DSDT", static_cast<std::uint32_t>(sizeof(AcpiTableHeader) + body.size()), 2);

        std::vector<std::uint8_t> table(sizeof(AcpiTableHeader) + body.size());
        std::memcpy(table.data(), &header, sizeof(AcpiTableHeader));
        std::memcpy(table.data() + sizeof(AcpiTableHeader), body.data(), body.size());
        finalizeRawTable(table);
        return table;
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

        AcpiMadt madt {};
        fillAcpiHeader(madt.header, "APIC", sizeof(madt), 4);
        madt.localApicAddress = static_cast<std::uint32_t>(LocalApicAddress);
        madt.flags = 1; // PCAT_COMPAT: an 8259 PIC pair is present.
        madt.lapicType = 0;
        madt.lapicLength = 8;
        madt.lapicProcessorId = 0;
        madt.lapicApicId = 0;
        madt.lapicFlags = 1; // Enabled.
        madt.ioapicType = 1;
        madt.ioapicLength = 12;
        madt.ioapicId = 0;
        madt.ioapicReserved = 0;
        madt.ioapicAddress = static_cast<std::uint32_t>(IoApicAddress);
        madt.ioapicGsiBase = 0;
        madt.isoType = 2;
        madt.isoLength = 10;
        madt.isoBus = 0; // ISA.
        madt.isoSource = 0; // IRQ 0 (PIT).
        madt.isoGsi = 2; // Routed to GSI 2 on the I/O APIC.
        madt.isoFlags = 0; // Conforms to bus defaults.
        setAcpiTableChecksum(madt);

        const std::array<std::uint8_t, 276> fadt = buildFadt();
        const std::vector<std::uint8_t> dsdt = buildDsdt();

        AcpiXsdt xsdt {};
        fillAcpiHeader(xsdt.header, "XSDT", sizeof(xsdt), 1);
        xsdt.entries[0] = AcpiFadtAddress;
        xsdt.entries[1] = AcpiMadtAddress;
        xsdt.entries[2] = AcpiMcfgAddress;
        setAcpiTableChecksum(xsdt);

        AcpiRsdp rsdp {};
        std::memcpy(rsdp.signature, "RSD PTR ", 8);
        std::memcpy(rsdp.oemId, "TVMM  ", 6);
        rsdp.revision = 2;
        rsdp.length = sizeof(AcpiRsdp);
        rsdp.xsdtAddress = AcpiXsdtAddress;
        setRsdpChecksums(rsdp);

        if (AcpiDsdtAddress + dsdt.size() > AcpiRegionAddress + AcpiRegionSize)
            throw std::runtime_error("ACPI tables exceed the reserved region");

        std::uint8_t* ram = memory.hostData();
        std::memcpy(ram + AcpiRsdpAddress, &rsdp, sizeof(rsdp));
        std::memcpy(ram + AcpiXsdtAddress, &xsdt, sizeof(xsdt));
        std::memcpy(ram + AcpiFadtAddress, fadt.data(), fadt.size());
        std::memcpy(ram + AcpiMadtAddress, &madt, sizeof(madt));
        std::memcpy(ram + AcpiMcfgAddress, &mcfg, sizeof(mcfg));
        std::memcpy(ram + AcpiDsdtAddress, dsdt.data(), dsdt.size());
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
    m_ioBus.registerDevice(firstPort, lastPort, device);
}

void Machine::addMmioDevice(std::uint64_t base, std::uint64_t size, MmioDevice& device)
{
    m_mmioBus.registerDevice(base, size, device);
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
    // The console event loop runs alongside the vCPU and is always stopped (and
    // the terminal restored) before run() returns, even if the guest faults.
    m_consoleHost.start();
    struct ConsoleHostGuard {
        ConsoleHost& host;
        ~ConsoleHostGuard() { host.stop(); }
    } guard { m_consoleHost };

    std::unique_ptr<Vcpu> vcpu = m_hypervisor->createVcpu(m_ioBus, m_mmioBus, m_vcpuConfig);
    vcpu->run();
}

} // namespace tinyvmm
