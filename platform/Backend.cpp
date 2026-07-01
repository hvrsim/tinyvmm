#include "platform/Hypervisor.h"

#if defined(__linux__)
#include "platform/kvm/KvmHypervisor.h"
#elif defined(_WIN32)
// TODO(windows): add the WHPX backend here, e.g.
//   #include "platform/whp/WhpHypervisor.h"
#error "tinyvmm: the Windows host backend (WHPX) is not implemented yet; see the platform/ seams"
#else
#error "tinyvmm: no host hypervisor backend for this operating system"
#endif

namespace tinyvmm {

// The single seam where a host backend is chosen. Each OS compiles exactly one
// branch; a new backend is added by extending the guarded include above, adding
// an #elif to this factory, and listing its sources in platform/CMakeLists.txt.
std::unique_ptr<Hypervisor> createHostHypervisor()
{
#if defined(__linux__)
    return KvmHypervisor::create();
#endif
}

} // namespace tinyvmm
