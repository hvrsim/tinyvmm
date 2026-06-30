#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

namespace tinyvmm {

class IoDevice;

// Routes guest port I/O to the device registered for a given port range.
// Backends call read()/write() when a vCPU traps on an I/O instruction.
class IoBus {
public:
    void registerDevice(std::uint16_t firstPort, std::uint16_t lastPort, IoDevice& device);
    void freeze();

    [[nodiscard]] std::uint32_t read(std::uint16_t port, std::uint8_t size) const;
    void write(std::uint16_t port, std::uint8_t size, std::uint32_t value);

private:
    struct Mapping {
        std::uint16_t firstPort;
        std::uint16_t lastPort;
        IoDevice* device;
    };

    [[nodiscard]] IoDevice* deviceForPort(std::uint16_t port) const;

    std::vector<Mapping> m_mappings;
    std::atomic_bool m_frozen { false };
};

} // namespace tinyvmm
