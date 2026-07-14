#pragma once

#include "platform/Vcpu.h" // GuestIoDispatcher

#include <atomic>
#include <cstdint>
#include <vector>

namespace tinyvmm {

class IoDevice;
class MmioDevice;

// The core device bus: it routes a vCPU's trapped guest accesses to the device
// registered for the target port range (port I/O) or physical-address range
// (MMIO). It is the sole implementation of the platform GuestIoDispatcher seam,
// so a backend reaches the whole device model through this one object without
// ever depending on core directly.
//
// Devices are registered up front; freeze() is called once before the guest
// runs. It sorts the mapping tables by start address so every trapped access is
// resolved with a binary search over disjoint ranges (the sorted range-map
// cloud-hypervisor and Firecracker use). After freeze() the tables are immutable
// and read locklessly from every vCPU thread.
class DeviceBus final : public GuestIoDispatcher {
public:
    void registerIoDevice(std::uint16_t firstPort, std::uint16_t lastPort, IoDevice& device);
    void registerMmioDevice(std::uint64_t base, std::uint64_t size, MmioDevice& device);
    void freeze();

    // GuestIoDispatcher: called by the platform vCPU on a trapped access.
    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override;
    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override;
    [[nodiscard]] bool mmioRead(std::uint64_t address, std::uint8_t size, std::uint64_t& value) override;
    [[nodiscard]] bool mmioWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value) override;

private:
    struct IoMapping {
        std::uint16_t firstPort;
        std::uint16_t lastPort;
        IoDevice* device;
    };
    struct MmioMapping {
        std::uint64_t base;
        std::uint64_t size;
        MmioDevice* device;
    };

    [[nodiscard]] IoDevice* deviceForPort(std::uint16_t port) const;
    [[nodiscard]] const MmioMapping* mappingForAddress(std::uint64_t address) const;

    std::vector<IoMapping> m_ioMappings;
    std::vector<MmioMapping> m_mmioMappings;
    std::atomic_bool m_frozen { false };
};

} // namespace tinyvmm
