#pragma once

#include "core/Vcpu.h"

#include <memory>
#include <string_view>

namespace tinyvmm {

struct MemoryRegion;
class IoBus;
class LegacyInterruptController;
class MmioBus;
class MsiController;

// Abstract hardware-acceleration backend. Each platform (KVM, WHPX, ...) provides
// a concrete implementation under platform/. The active backend is selected at
// configure time and instantiated through createHostHypervisor().
class Hypervisor {
public:
    virtual ~Hypervisor() = default;

    [[nodiscard]] virtual std::string_view name() const = 0;

    // The MSI controller used to deliver message-signalled interrupts, or nullptr
    // if the backend cannot inject interrupts. Valid for the backend's lifetime.
    [[nodiscard]] virtual MsiController* msiController() { return nullptr; }

    // The legacy interrupt controller used by ISA devices, or nullptr if the
    // backend cannot inject line-based interrupts.
    [[nodiscard]] virtual LegacyInterruptController* legacyInterruptController() { return nullptr; }

    // Optional: bring up an interrupt controller / system timer (e.g. an
    // in-kernel PIC/IOAPIC/LAPIC and PIT). Must be called before createVcpu().
    // Backends without one may leave this as a no-op.
    virtual void createInterruptController() { }

    virtual void mapMemory(const MemoryRegion& region) = 0;
    [[nodiscard]] virtual std::unique_ptr<Vcpu> createVcpu(IoBus& ioBus, MmioBus& mmioBus, const VcpuConfig& config) = 0;
};

// Defined by platform/Backend.cpp. Throws std::exception on failure.
[[nodiscard]] std::unique_ptr<Hypervisor> createHostHypervisor();

} // namespace tinyvmm
