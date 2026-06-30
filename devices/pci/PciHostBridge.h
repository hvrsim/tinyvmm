#pragma once

#include "core/IoDevice.h"
#include "core/MmioDevice.h"
#include "core/PciConfigSpace.h"
#include "core/PciDevice.h"

#include <cstdint>
#include <optional>
#include <shared_mutex>
#include <vector>

namespace tinyvmm {

// The PCI configuration mechanism #1 (CONFIG_ADDRESS at 0xCF8, CONFIG_DATA at
// 0xCFC), plus a simple MMIO aperture for endpoint BARs. Config accesses route to
// registered functions, while BAR accesses are resolved dynamically from each
// function's current config-space BAR state.
class PciHostBridge final : public IoDevice, public MmioDevice {
public:
    PciHostBridge();

    static constexpr std::uint16_t ConfigAddressPort = 0xcf8;
    static constexpr std::uint16_t ConfigDataPort = 0xcfc;
    static constexpr std::uint16_t LastPort = 0xcff;
    static constexpr std::uint64_t MmioWindowBase = PciMmioWindowBase;
    static constexpr std::uint64_t MmioWindowSize = PciMmioWindowSize;
    static constexpr std::uint64_t EcamBase = PciEcamBase;
    static constexpr std::uint64_t EcamWindowSize = PciEcamWindowSize;

    void addDevice(std::uint8_t bus, std::uint8_t device, std::uint8_t function, PciDevice& pciDevice);

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;

    [[nodiscard]] std::uint64_t mmioRead(std::uint64_t offset, std::uint8_t size) override;
    void mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) override;

    [[nodiscard]] std::uint64_t ecamRead(std::uint64_t offset, std::uint8_t size);
    void ecamWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value);

private:
    static constexpr std::uint16_t BusCount = 256;
    static constexpr std::uint8_t DeviceCount = 32;
    static constexpr std::uint8_t FunctionsPerDevice = 8;
    static constexpr std::uint64_t EcamFunctionSize = 0x1000;
    static constexpr std::uint64_t EcamDeviceSize = FunctionsPerDevice * EcamFunctionSize;
    static constexpr std::uint64_t EcamBusSize = DeviceCount * EcamDeviceSize;
    static constexpr std::uint64_t BarPageSize = 0x1000;
    static constexpr std::size_t TotalFunctions = BusCount * DeviceCount * FunctionsPerDevice;
    static constexpr std::size_t BarPageCount = MmioWindowSize / BarPageSize;

    struct Slot {
        std::uint8_t bus;
        std::uint8_t device;
        std::uint8_t function;
        PciDevice* pciDevice;
    };

    struct BarMapping {
        PciDevice* pciDevice { nullptr };
        MmioDevice* mmioDevice { nullptr };
        std::uint64_t base { 0 };
        std::uint64_t size { 0 };
    };

    // Minimal PCI host bridge presented at 00:00.0. Guests (notably Linux, whose
    // type-1 probe sanity-checks bus 0 for a host bridge or Intel function before
    // enabling PCI) require a device here. Modelled on the Intel 440FX host bridge.
    class RootBridge final : public PciDevice {
    public:
        RootBridge();

        [[nodiscard]] std::uint32_t configRead(std::uint16_t offset, std::uint8_t size) override;
        void configWrite(std::uint16_t offset, std::uint8_t size, std::uint32_t value) override;

    private:
        PciConfigSpace m_config;
    };

    [[nodiscard]] static std::size_t functionIndex(std::uint8_t bus, std::uint8_t device, std::uint8_t function);
    [[nodiscard]] PciDevice* deviceForAddress(std::uint32_t address) const;
    [[nodiscard]] PciDevice* deviceForBdf(std::uint8_t bus, std::uint8_t device, std::uint8_t function) const;
    [[nodiscard]] std::optional<BarMapping> barMappingForAddress(std::uint64_t address) const;
    void assignBars(PciDevice& pciDevice);
    void rebuildBarMappings();
    [[nodiscard]] std::uint64_t allocateBar(std::uint64_t size);
    [[nodiscard]] std::uint64_t configRead(PciDevice& pciDevice, std::uint16_t offset, std::uint8_t size) const;
    void configWrite(PciDevice& pciDevice, std::uint16_t offset, std::uint8_t size, std::uint64_t value);

    RootBridge m_rootBridge;
    std::uint32_t m_configAddress { 0 };
    std::uint64_t m_nextMmioBase { MmioWindowBase };
    std::vector<PciDevice*> m_functions;
    std::vector<BarMapping> m_barPageMap;
    std::vector<Slot> m_slots;
    mutable std::shared_mutex m_mutex;
};

class PciEcamWindow final : public MmioDevice {
public:
    explicit PciEcamWindow(PciHostBridge& hostBridge);

    [[nodiscard]] std::uint64_t mmioRead(std::uint64_t offset, std::uint8_t size) override;
    void mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) override;

private:
    PciHostBridge& m_hostBridge;
};

} // namespace tinyvmm
