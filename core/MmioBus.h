#pragma once

#include <atomic>
#include <cstdint>
#include <vector>

namespace tinyvmm {

class MmioDevice;

// Routes guest memory-mapped I/O to the device registered for a physical address
// range. Backends call tryRead()/tryWrite() on a KVM_EXIT_MMIO; an unhandled
// address leaves the access to the backend's default policy.
class MmioBus {
public:
    void registerDevice(std::uint64_t base, std::uint64_t size, MmioDevice& device);
    void freeze();

    [[nodiscard]] bool tryRead(std::uint64_t address, std::uint8_t size, std::uint64_t& value) const;
    [[nodiscard]] bool tryWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value);

private:
    struct Mapping {
        std::uint64_t base;
        std::uint64_t size;
        MmioDevice* device;
    };

    [[nodiscard]] const Mapping* mappingFor(std::uint64_t address) const;

    std::vector<Mapping> m_mappings;
    std::atomic_bool m_frozen { false };
};

} // namespace tinyvmm
