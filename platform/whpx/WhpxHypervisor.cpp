#include "platform/whpx/WhpxHypervisor.h"

#include <stdexcept>

namespace tinyvmm {

// TODO: Implement using the Windows Hypervisor Platform API (WinHvPlatform.h):
//   WHvCreatePartition -> WHvSetupPartition -> WHvMapGpaRange
//   -> WHvCreateVirtualProcessor -> WHvRunVirtualProcessor, dispatching
//   WHvRunVpExitReasonX64IoPortAccess exits to the IoBus.

std::unique_ptr<Hypervisor> WhpxHypervisor::create()
{
    throw std::runtime_error("WHPX backend is not yet implemented");
}

void WhpxHypervisor::mapMemory(const MemoryRegion&)
{
}

std::unique_ptr<Vcpu> WhpxHypervisor::createVcpu(IoBus&, MmioBus&, const VcpuConfig&)
{
    throw std::runtime_error("WHPX backend is not yet implemented");
}

} // namespace tinyvmm
