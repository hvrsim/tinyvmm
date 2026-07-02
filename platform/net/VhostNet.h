#pragma once

#include "platform/NetworkBackend.h"

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace tinyvmm {

class EventController;

struct VhostNetQueueConfig {
    std::uint32_t index { 0 };
    std::uint16_t size { 0 };
    bool packed { false };
    std::uint64_t descriptorArea { 0 };
    std::uint64_t driverArea { 0 };
    std::uint64_t deviceArea { 0 };
    std::uint16_t availableIndex { 0 };
    std::uint64_t notifyAddress { 0 };
    NetworkNativeHandle backendHandle { InvalidNetworkHandle };
    std::uint64_t msiAddress { 0 };
    std::uint32_t msiData { 0 };
};

struct VhostNetConfig {
    std::span<std::uint8_t> guestRam;
    std::uint64_t features { 0 };
    EventController* events { nullptr };
    std::vector<VhostNetQueueConfig> queues;
};

class VhostNetAccelerator {
public:
    virtual ~VhostNetAccelerator() = default;

    VhostNetAccelerator(const VhostNetAccelerator&) = delete;
    VhostNetAccelerator& operator=(const VhostNetAccelerator&) = delete;

    virtual void shutdown() = 0;

protected:
    VhostNetAccelerator() = default;
};

[[nodiscard]] std::unique_ptr<VhostNetAccelerator> createVhostNetAccelerator(const VhostNetConfig& config);

} // namespace tinyvmm
