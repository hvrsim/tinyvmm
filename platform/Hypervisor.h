#pragma once

#include "platform/Vcpu.h"

#include <memory>
#include <string_view>

namespace tinyvmm {

struct MemoryRegion;
class GuestIoDispatcher;
class EventController;
class LegacyInterruptController;
class MsiController;

// Abstract hardware-acceleration backend. The core Machine depends only on this
// interface, so host backends can be added without changing core code.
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

    // Optional host event acceleration surface (Linux ioeventfd/irqfd). Devices
    // use it only when present and otherwise keep trapping to userspace.
    [[nodiscard]] virtual EventController* eventController() { return nullptr; }

    // Optional: bring up an interrupt controller / system timer (e.g. an
    // in-kernel PIC/IOAPIC/LAPIC and PIT). Must be called before createVcpu().
    // Backends without one may leave this as a no-op.
    virtual void createInterruptController() { }

    virtual void mapMemory(const MemoryRegion& region) = 0;
    [[nodiscard]] virtual std::unique_ptr<Vcpu> createVcpu(std::uint32_t id, GuestIoDispatcher& io, const VcpuConfig& config) = 0;
};

// Defined by platform/Backend.cpp. Throws std::exception on failure.
[[nodiscard]] std::unique_ptr<Hypervisor> createHostHypervisor(std::uint32_t cpuCount);

} // namespace tinyvmm
