#include "core/Hypervisor.h"

#if defined(__linux__)
#include "platform/kvm/KvmHypervisor.h"
#elif defined(_WIN32)
#include "platform/whpx/WhpxHypervisor.h"
#else
#include "platform/null/NullHypervisor.h"
#endif

namespace tinyvmm {

std::unique_ptr<Hypervisor> createHostHypervisor()
{
#if defined(__linux__)
    return KvmHypervisor::create();
#elif defined(_WIN32)
    return WhpxHypervisor::create();
#else
    return NullHypervisor::create();
#endif
}

} // namespace tinyvmm
