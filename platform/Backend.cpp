#include "platform/Hypervisor.h"

#if defined(__linux__)
#include "platform/kvm/KvmHypervisor.h"
#else
#error "tinyvmm currently supports KVM on Linux only"
#endif

namespace tinyvmm {

std::unique_ptr<Hypervisor> createHostHypervisor()
{
#if defined(__linux__)
    return KvmHypervisor::create();
#endif
}

} // namespace tinyvmm
