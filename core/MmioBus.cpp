#include "core/MmioBus.h"

#include "core/MmioDevice.h"

namespace tinyvmm {

void MmioBus::registerDevice(std::uint64_t base, std::uint64_t size, MmioDevice& device)
{
    m_mappings.push_back({ base, size, &device });
}

const MmioBus::Mapping* MmioBus::mappingFor(std::uint64_t address) const
{
    for (const auto& mapping : m_mappings) {
        if (address >= mapping.base && address < mapping.base + mapping.size)
            return &mapping;
    }
    return nullptr;
}

bool MmioBus::tryRead(std::uint64_t address, std::uint8_t size, std::uint64_t& value) const
{
    const Mapping* mapping = mappingFor(address);
    if (!mapping)
        return false;
    value = mapping->device->mmioRead(address - mapping->base, size);
    return true;
}

bool MmioBus::tryWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value)
{
    const Mapping* mapping = mappingFor(address);
    if (!mapping)
        return false;
    mapping->device->mmioWrite(address - mapping->base, size, value);
    return true;
}

} // namespace tinyvmm
