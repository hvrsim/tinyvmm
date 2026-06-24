#include "platform/null/NullHypervisor.h"

#include "core/Vcpu.h"

#include <memory>
#include <stdexcept>

namespace tinyvmm {

namespace {

    class NullVcpu final : public Vcpu {
    public:
        void run() override
        {
            throw std::runtime_error("no hardware-acceleration backend is available on this platform");
        }
    };

} // namespace

std::unique_ptr<Hypervisor> NullHypervisor::create()
{
    return std::unique_ptr<Hypervisor>(new NullHypervisor);
}

void NullHypervisor::mapMemory(const MemoryRegion&)
{
}

std::unique_ptr<Vcpu> NullHypervisor::createVcpu(IoBus&, MmioBus&, const VcpuConfig&)
{
    return std::make_unique<NullVcpu>();
}

} // namespace tinyvmm
