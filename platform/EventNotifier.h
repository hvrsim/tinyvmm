#pragma once

#include <cstdint>
#include <memory>

namespace tinyvmm {

// Host event object used to connect accelerated I/O paths to the hypervisor. On
// Linux this is an eventfd; other backends can return nullptr until they grow an
// equivalent primitive.
class EventNotifier {
public:
    virtual ~EventNotifier() = default;

    EventNotifier(const EventNotifier&) = delete;
    EventNotifier& operator=(const EventNotifier&) = delete;

    [[nodiscard]] virtual std::intptr_t nativeHandle() const = 0;
    virtual bool signal() = 0;

protected:
    EventNotifier() = default;
};

// RAII registration returned by EventController. Destroying it disconnects the
// event from the hypervisor before the notifier fd/handle is closed.
class EventRegistration {
public:
    virtual ~EventRegistration() = default;

    EventRegistration(const EventRegistration&) = delete;
    EventRegistration& operator=(const EventRegistration&) = delete;

    // Abandon explicit unregister. Used on VM teardown, where closing the KVM VM
    // fd will drop ioeventfd/irqfd state and we must not block trying to unwind
    // data-path acceleration while the guest is already gone.
    virtual void dismiss() = 0;

protected:
    EventRegistration() = default;
};

// Optional hypervisor eventfd/irqfd/ioeventfd surface. Devices use this only
// through platform abstractions; unsupported hosts leave Hypervisor::events()
// null and keep the existing userspace exits.
class EventController {
public:
    virtual ~EventController() = default;

    [[nodiscard]] virtual std::unique_ptr<EventNotifier> createEventNotifier() = 0;

    [[nodiscard]] virtual std::unique_ptr<EventRegistration> registerMmioEvent(
        std::uint64_t address, std::uint32_t length, EventNotifier& notifier)
        = 0;

    [[nodiscard]] virtual std::unique_ptr<EventRegistration> registerMsiEvent(
        EventNotifier& notifier, std::uint64_t address, std::uint32_t data)
        = 0;

protected:
    EventController() = default;
};

} // namespace tinyvmm
