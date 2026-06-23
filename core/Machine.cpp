#include "core/Machine.h"

#include "core/IoDevice.h"
#include "core/Vcpu.h"

#include <cstring>
#include <stdexcept>

namespace tinyvmm {

Machine::Machine(const MachineConfig& config)
    : m_memory(config.memorySizeBytes)
{
    m_hypervisor = createHostHypervisor();
    m_hypervisor->mapMemory(m_memory);
}

void Machine::addIoDevice(std::uint16_t firstPort, std::uint16_t lastPort, IoDevice& device)
{
    m_ioBus.registerDevice(firstPort, lastPort, device);
}

void Machine::loadImage(std::span<const std::uint8_t> image, std::uint64_t guestAddress)
{
    if (guestAddress > m_memory.size() || image.size() > m_memory.size() - guestAddress)
        throw std::out_of_range("guest image does not fit in physical memory");

    std::memcpy(m_memory.hostData() + guestAddress, image.data(), image.size());
}

void Machine::run()
{
    std::unique_ptr<Vcpu> vcpu = m_hypervisor->createVcpu(m_ioBus);
    vcpu->run();
}

} // namespace tinyvmm
