#pragma once

#include <memory>
#include <string_view>

namespace tinyvmm {

class GuestMemory;
class IoBus;
class Vcpu;

// Abstract hardware-acceleration backend. Each platform (KVM, WHPX, ...) provides
// a concrete implementation under platform/. The active backend is selected at
// configure time and instantiated through createHostHypervisor().
class Hypervisor {
public:
    virtual ~Hypervisor() = default;

    [[nodiscard]] virtual std::string_view name() const = 0;
    virtual void mapMemory(const GuestMemory& memory) = 0;
    [[nodiscard]] virtual std::unique_ptr<Vcpu> createVcpu(IoBus& ioBus) = 0;
};

// Defined by platform/Backend.cpp. Throws std::exception on failure.
[[nodiscard]] std::unique_ptr<Hypervisor> createHostHypervisor();

} // namespace tinyvmm
