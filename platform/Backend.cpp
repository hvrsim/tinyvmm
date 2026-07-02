#include "platform/Hypervisor.h"

#if defined(__linux__)
#include "platform/kvm/KvmHypervisor.h"
#elif defined(_WIN32)
#include "platform/whp/WhpHypervisor.h"
#else
#error "tinyvmm: no host hypervisor backend for this operating system"
#endif

namespace tinyvmm {

// The single seam where a host backend is chosen. Each OS compiles exactly one
// branch; a new backend is added by extending the guarded include above, adding
// an #elif to this factory, and listing its sources in platform/CMakeLists.txt.
std::unique_ptr<Hypervisor> createHostHypervisor(std::uint32_t cpuCount)
{
#if defined(__linux__)
    static_cast<void>(cpuCount);
    return KvmHypervisor::create();
#elif defined(_WIN32)
    return WhpHypervisor::create(cpuCount);
#endif
}

} // namespace tinyvmm
