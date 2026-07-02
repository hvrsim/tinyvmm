#include "platform/net/VhostNet.h"

namespace tinyvmm {

std::unique_ptr<VhostNetAccelerator> createVhostNetAccelerator(const VhostNetConfig&)
{
    return nullptr;
}

} // namespace tinyvmm
