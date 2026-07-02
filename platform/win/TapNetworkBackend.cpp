#include "platform/net/TapNetworkBackend.h"

#include <stdexcept>

namespace tinyvmm {

std::vector<std::unique_ptr<NetworkBackend>> createTapNetworkBackends(std::string_view interfaceName, std::uint16_t queueCount)
{
    static_cast<void>(interfaceName);
    static_cast<void>(queueCount);
    throw std::runtime_error("tap networking is not available on Windows; use [net] mode=user");
}

} // namespace tinyvmm
