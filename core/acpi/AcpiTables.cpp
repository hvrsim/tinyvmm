#include "core/acpi/AcpiTables.h"

#include "core/PciDevice.h"
#include "core/SerialPort.h"
#include "core/acpi/AcpiPlatform.h"
#include "core/acpi/Aml.h"
#include "platform/GuestMemory.h"
#include "platform/Vcpu.h"

#include <array>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace tinyvmm {

namespace {

    constexpr std::uint8_t SystemIoAddressSpace = 1;
    constexpr std::uint8_t ByteAccess = 1;
    constexpr std::uint8_t DwordAccess = 3;

    constexpr std::uint32_t FadtFlagTmrValExt = 1u << 8;
    constexpr std::uint32_t FadtFlagResetRegSup = 1u << 10;
    constexpr std::uint32_t FadtFlagHwReducedAcpi = 1u << 20;

    constexpr std::uint16_t IapcBootArchLegacyDevices = 1u << 0;
    constexpr std::uint16_t IapcBootArch8042 = 1u << 1;
    constexpr std::uint16_t IapcBootArchVgaNotPresent = 1u << 2;

    constexpr std::uint32_t MadtFlagPcatCompat = 1u << 0;
    constexpr std::uint32_t MadtLocalApicEnabled = 1u << 0;

#pragma pack(push, 1)
    struct AcpiTableHeader {
        char signature[4];
        std::uint32_t length;
        std::uint8_t revision;
        std::uint8_t checksum;
        char oemId[6];
        char oemTableId[8];
        std::uint32_t oemRevision;
        char creatorId[4];
        std::uint32_t creatorRevision;
    };

    struct GenericAddressStructure {
        std::uint8_t addressSpaceId;
        std::uint8_t registerBitWidth;
        std::uint8_t registerBitOffset;
        std::uint8_t accessSize;
        std::uint64_t address;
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

    struct AcpiMadtHeader {
        AcpiTableHeader header;
        std::uint32_t localApicAddress;
        std::uint32_t flags;
    };

    struct AcpiMadtIoApic {
        std::uint8_t type;
        std::uint8_t length;
        std::uint8_t ioApicId;
        std::uint8_t reserved;
        std::uint32_t ioApicAddress;
        std::uint32_t gsiBase;
    };

    struct AcpiMadtLocalApic {
        std::uint8_t type;
        std::uint8_t length;
        std::uint8_t processorUid;
        std::uint8_t apicId;
        std::uint32_t flags;
    };

    struct AcpiMadtInterruptSourceOverride {
        std::uint8_t type;
        std::uint8_t length;
        std::uint8_t bus;
        std::uint8_t source;
        std::uint32_t gsi;
        std::uint16_t flags;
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
    static_assert(sizeof(GenericAddressStructure) == 12, "ACPI GAS ABI");
    static_assert(sizeof(AcpiRsdp) == 36, "ACPI 2.0 RSDP ABI");
    static_assert(sizeof(AcpiMadtHeader) == 44, "ACPI MADT header ABI");
    static_assert(sizeof(AcpiMadtIoApic) == 12, "ACPI MADT I/O APIC ABI");
    static_assert(sizeof(AcpiMadtLocalApic) == 8, "ACPI MADT Local APIC ABI");
    static_assert(sizeof(AcpiMadtInterruptSourceOverride) == 10, "ACPI MADT ISO ABI");
    static_assert(sizeof(AcpiMcfgAllocation) == 16, "ACPI MCFG allocation ABI");
    static_assert(sizeof(AcpiMcfg) == 60, "ACPI MCFG ABI");

    void appendBytes(std::vector<std::uint8_t>& out, std::span<const std::uint8_t> bytes)
    {
        out.insert(out.end(), bytes.begin(), bytes.end());
    }

    template <typename T>
    void appendObject(std::vector<std::uint8_t>& out, const T& object)
    {
        const auto bytes = std::as_bytes(std::span<const T>(&object, 1));
        appendBytes(out, { reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size() });
    }

    std::uint8_t acpiChecksum(std::span<const std::uint8_t> bytes)
    {
        std::uint8_t sum = 0;
        for (std::uint8_t byte : bytes)
            sum = static_cast<std::uint8_t>(sum + byte);
        return static_cast<std::uint8_t>(0 - sum);
    }

    void fillAcpiHeader(AcpiTableHeader& header, const char (&signature)[5], std::uint32_t length, std::uint8_t revision)
    {
        std::memcpy(header.signature, signature, 4);
        header.length = length;
        header.revision = revision;
        std::memcpy(header.oemId, "TVMM  ", 6);
        std::memcpy(header.oemTableId, "TINYVMM ", 8);
        header.oemRevision = 1;
        std::memcpy(header.creatorId, "TVMM", 4);
        header.creatorRevision = 1;
    }

    void finalizeTable(std::vector<std::uint8_t>& table)
    {
        // The checksum lives at offset 9 of the ACPI header; the guard both keeps
        // the access in bounds and gives the optimizer a provable lower size bound
        // (silencing a GCC -O3 -Wstringop-overflow false positive).
        if (table.size() < sizeof(AcpiTableHeader))
            return;
        table[9] = 0;
        table[9] = acpiChecksum(table);
    }

    template <typename T>
    void setAcpiTableChecksum(T& table)
    {
        table.header.checksum = 0;
        const auto bytes = std::as_bytes(std::span<T>(&table, 1));
        table.header.checksum = acpiChecksum({ reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size() });
    }

    void setRsdpChecksums(AcpiRsdp& rsdp)
    {
        rsdp.checksum = 0;
        rsdp.extendedChecksum = 0;
        const auto bytes = std::as_bytes(std::span<AcpiRsdp>(&rsdp, 1));
        const auto* data = reinterpret_cast<const std::uint8_t*>(bytes.data());
        rsdp.checksum = acpiChecksum({ data, 20 });
        rsdp.extendedChecksum = acpiChecksum({ data, bytes.size() });
    }

    GenericAddressStructure systemIoGas(std::uint16_t port, std::uint8_t bitWidth, std::uint8_t accessSize)
    {
        return {
            .addressSpaceId = SystemIoAddressSpace,
            .registerBitWidth = bitWidth,
            .registerBitOffset = 0,
            .accessSize = accessSize,
            .address = port,
        };
    }

    void writeGas(std::uint8_t* destination, const GenericAddressStructure& gas)
    {
        std::memcpy(destination, &gas, sizeof(gas));
    }

    void putLeBytes(std::uint8_t* destination, std::uint64_t value, std::size_t count)
    {
        for (std::size_t i = 0; i < count; ++i)
            destination[i] = static_cast<std::uint8_t>(value >> (8 * i));
    }

    std::vector<std::uint8_t> buildFadt(std::uint64_t dsdtAddress)
    {
        std::array<std::uint8_t, 276> fadt {};
        std::uint8_t* f = fadt.data();

        AcpiTableHeader header {};
        fillAcpiHeader(header, "FACP", static_cast<std::uint32_t>(fadt.size()), 6);
        std::memcpy(f, &header, sizeof(header));

        putLeBytes(f + 76, AcpiPmTimerPort, 4); // PM_TMR_BLK.
        f[91] = 4; // PM_TMR_LEN.
        f[108] = 0x32; // Century register in the MC146818-compatible RTC.
        putLeBytes(f + 109, IapcBootArchLegacyDevices | IapcBootArch8042 | IapcBootArchVgaNotPresent, 2);
        putLeBytes(f + 112, FadtFlagHwReducedAcpi | FadtFlagResetRegSup | FadtFlagTmrValExt, 4);
        writeGas(f + 116, systemIoGas(AcpiPmResetPort, 8, ByteAccess));
        f[128] = AcpiPmResetValue;
        f[131] = 5; // ACPI 6.5 minor version, matching Firecracker's table model.
        putLeBytes(f + 140, dsdtAddress, 8); // X_DSDT.
        writeGas(f + 208, systemIoGas(AcpiPmTimerPort, 32, DwordAccess)); // X_PM_TMR_BLK.
        writeGas(f + 244, systemIoGas(AcpiPmSleepControlPort, 8, ByteAccess));
        writeGas(f + 256, systemIoGas(AcpiPmSleepStatusPort, 8, ByteAccess));
        std::memcpy(f + 268, "TINYVMM ", 8);

        std::vector<std::uint8_t> table(fadt.begin(), fadt.end());
        finalizeTable(table);
        return table;
    }

    void addSerialDevice(AmlBuilder& dsdt, std::size_t index)
    {
        constexpr std::array<std::string_view, X86SerialPortCount> DeviceNames {
            "\\_SB_.COM1",
            "\\_SB_.COM2",
            "\\_SB_.COM3",
            "\\_SB_.COM4",
        };

        const SerialPortDefinition& port = X86SerialPorts[index];
        AmlBuilder com;
        com.nameEisaId("_HID", "PNP0501");
        com.nameInteger("_UID", index);
        com.nameInteger("_STA", 0x0f);
        AmlBuilder resources;
        resources.ioPort(port.base, static_cast<std::uint16_t>(port.base + 7), 8, 8);
        resources.irqNoFlags(port.irq);
        com.nameResourceTemplate("_CRS", resources);
        dsdt.device(DeviceNames[index], com);
    }

    std::vector<std::uint8_t> buildDsdt(const std::array<bool, X86SerialPortCount>& serialPorts)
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

        for (std::size_t i = 0; i < serialPorts.size(); ++i) {
            if (serialPorts[i])
                addSerialDevice(dsdt, i);
        }

        // Linux accepts MMCONFIG only when firmware reserves the ECAM window in
        // E820 or a motherboard resource device.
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
        finalizeTable(table);
        return table;
    }

    std::vector<std::uint8_t> buildMadt(std::uint32_t cpuCount)
    {
        std::vector<std::uint8_t> entries;
        const AcpiMadtIoApic ioApic {
            .type = 1,
            .length = static_cast<std::uint8_t>(sizeof(AcpiMadtIoApic)),
            .ioApicId = 0,
            .reserved = 0,
            .ioApicAddress = static_cast<std::uint32_t>(X86IoApicAddress),
            .gsiBase = 0,
        };
        appendObject(entries, ioApic);

        for (std::uint32_t cpu = 0; cpu < cpuCount; ++cpu) {
            const AcpiMadtLocalApic localApic {
                .type = 0,
                .length = static_cast<std::uint8_t>(sizeof(AcpiMadtLocalApic)),
                .processorUid = static_cast<std::uint8_t>(cpu),
                .apicId = static_cast<std::uint8_t>(cpu),
                .flags = MadtLocalApicEnabled,
            };
            appendObject(entries, localApic);
        }

        const AcpiMadtInterruptSourceOverride pitOverride {
            .type = 2,
            .length = static_cast<std::uint8_t>(sizeof(AcpiMadtInterruptSourceOverride)),
            .bus = 0,
            .source = 0,
            .gsi = 2,
            .flags = 0,
        };
        appendObject(entries, pitOverride);

        AcpiMadtHeader header {};
        fillAcpiHeader(header.header, "APIC", static_cast<std::uint32_t>(sizeof(header) + entries.size()), 6);
        header.localApicAddress = static_cast<std::uint32_t>(X86LocalApicAddress);
        header.flags = MadtFlagPcatCompat;

        std::vector<std::uint8_t> table;
        appendObject(table, header);
        appendBytes(table, { entries.data(), entries.size() });
        finalizeTable(table);
        return table;
    }

    AcpiMcfg buildMcfg()
    {
        AcpiMcfg mcfg {};
        fillAcpiHeader(mcfg.header, "MCFG", sizeof(mcfg), 1);
        mcfg.allocations[0] = {
            .baseAddress = PciEcamBase,
            .pciSegmentGroup = 0,
            .startBus = 0,
            .endBus = 0,
            .reserved = 0,
        };
        setAcpiTableChecksum(mcfg);
        return mcfg;
    }

    std::vector<std::uint8_t> buildXsdt(std::span<const std::uint64_t> entries)
    {
        AcpiTableHeader header {};
        fillAcpiHeader(header, "XSDT", static_cast<std::uint32_t>(sizeof(header) + entries.size_bytes()), 1);

        std::vector<std::uint8_t> table;
        appendObject(table, header);
        const auto bytes = std::as_bytes(entries);
        appendBytes(table, { reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size() });
        finalizeTable(table);
        return table;
    }

    AcpiRsdp buildRsdp(std::uint64_t xsdtAddress)
    {
        AcpiRsdp rsdp {};
        std::memcpy(rsdp.signature, "RSD PTR ", 8);
        std::memcpy(rsdp.oemId, "TVMM  ", 6);
        rsdp.revision = 2;
        rsdp.length = sizeof(AcpiRsdp);
        rsdp.xsdtAddress = xsdtAddress;
        setRsdpChecksums(rsdp);
        return rsdp;
    }

    void copyTable(GuestMemory& memory, std::uint64_t address, std::span<const std::uint8_t> table)
    {
        if (address < AcpiRegionAddress || address + table.size() > AcpiRegionAddress + AcpiRegionSize)
            throw std::runtime_error("ACPI tables exceed the reserved region");
        std::memcpy(memory.hostData() + address, table.data(), table.size());
    }

} // namespace

void writeAcpiTables(GuestMemory& memory, const std::array<bool, X86SerialPortCount>& serialPorts, std::uint32_t cpuCount)
{
    if (cpuCount == 0 || cpuCount > MaxVcpuCount)
        throw std::runtime_error("ACPI CPU count is out of range");
    if (memory.size() < AcpiRegionAddress + AcpiRegionSize)
        throw std::runtime_error("guest memory is too small for ACPI tables");

    std::memset(memory.hostData() + AcpiRegionAddress, 0, AcpiRegionSize);

    const std::vector<std::uint8_t> dsdt = buildDsdt(serialPorts);
    std::uint64_t cursor = AcpiRsdpAddress + sizeof(AcpiRsdp);
    const std::uint64_t dsdtAddress = cursor;
    cursor += dsdt.size();

    const std::vector<std::uint8_t> fadt = buildFadt(dsdtAddress);
    const std::uint64_t fadtAddress = cursor;
    cursor += fadt.size();

    const std::vector<std::uint8_t> madt = buildMadt(cpuCount);
    const std::uint64_t madtAddress = cursor;
    cursor += madt.size();

    AcpiMcfg mcfg = buildMcfg();
    const auto mcfgBytes = std::as_bytes(std::span<AcpiMcfg>(&mcfg, 1));
    const std::uint64_t mcfgAddress = cursor;
    cursor += mcfgBytes.size();

    const std::array<std::uint64_t, 3> xsdtEntries { fadtAddress, madtAddress, mcfgAddress };
    const std::vector<std::uint8_t> xsdt = buildXsdt(xsdtEntries);
    const std::uint64_t xsdtAddress = cursor;
    cursor += xsdt.size();

    if (cursor > AcpiRegionAddress + AcpiRegionSize)
        throw std::runtime_error("ACPI tables exceed the reserved region");

    const AcpiRsdp rsdp = buildRsdp(xsdtAddress);
    std::memcpy(memory.hostData() + AcpiRsdpAddress, &rsdp, sizeof(rsdp));
    copyTable(memory, dsdtAddress, dsdt);
    copyTable(memory, fadtAddress, fadt);
    copyTable(memory, madtAddress, madt);
    copyTable(memory, mcfgAddress, { reinterpret_cast<const std::uint8_t*>(mcfgBytes.data()), mcfgBytes.size() });
    copyTable(memory, xsdtAddress, xsdt);
}

} // namespace tinyvmm
