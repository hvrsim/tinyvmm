#pragma once

#include "core/GuestMemory.h"
#include "core/Hypervisor.h"
#include "core/IoBus.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>

namespace tinyvmm {

class IoDevice;

struct MachineConfig {
    std::size_t memorySizeBytes { 64ull * 1024 * 1024 };
};

// Owns the guest's memory, I/O bus, and acceleration backend, and ties them
// together into a runnable virtual machine.
class Machine {
public:
    explicit Machine(const MachineConfig& config);

    void addIoDevice(std::uint16_t firstPort, std::uint16_t lastPort, IoDevice& device);
    void loadImage(std::span<const std::uint8_t> image, std::uint64_t guestAddress);
    void run();

    [[nodiscard]] std::string_view hypervisorName() const { return m_hypervisor->name(); }

private:
    GuestMemory m_memory;
    IoBus m_ioBus;
    std::unique_ptr<Hypervisor> m_hypervisor;
};

} // namespace tinyvmm
