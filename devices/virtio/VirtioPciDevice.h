#pragma once

#include "core/Device.h"
#include "core/PciConfigSpace.h"
#include "core/PciDevice.h"
#include "devices/virtio/VirtQueue.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace tinyvmm {

class EventController;
class MsiController;

struct VirtioPciDeviceConfig {
    std::uint16_t virtioDeviceId { 0 };
    std::uint8_t classCode { 0 };
    std::uint8_t subclass { 0 };
    std::uint8_t programmingInterface { 0 };
    std::uint16_t queueCount { 1 };
    std::uint16_t queueSize { 256 };
    std::uint64_t deviceFeatures { 0 };
    std::uint64_t transportFeatures { VirtioFeature::ModernRing };
    std::uint32_t deviceConfigSize { 0x1000 };
};

// Modern virtio-pci transport with a queue-per-core data plane. Each virtqueue is
// guarded by its own mutex, so notifications and asynchronous completions for
// different queues run fully in parallel; only the brief MSI-X delivery shares a
// lock. Locks are always taken in the order transport < queue[i] < irq.
class VirtioPciDevice : public PciDevice, public MmioDevice {
public:
    static constexpr std::uint16_t PciVendorId = 0x1af4;
    static constexpr std::uint64_t BarSize = 0x8000;

    [[nodiscard]] std::uint32_t configRead(std::uint16_t offset, std::uint8_t size) override;
    void configWrite(std::uint16_t offset, std::uint8_t size, std::uint32_t value) override;
    [[nodiscard]] std::uint8_t barCount() const override { return m_configSpace.barCount(); }
    [[nodiscard]] PciBar bar(std::uint8_t index) const override;
    void setBarBase(std::uint8_t index, std::uint64_t base) override;
    [[nodiscard]] bool ioSpaceEnabled() const override;
    [[nodiscard]] bool memorySpaceEnabled() const override;
    [[nodiscard]] bool busMasterEnabled() const override;

    [[nodiscard]] std::uint64_t mmioRead(std::uint64_t offset, std::uint8_t size) override;
    void mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) override;

protected:
    VirtioPciDevice(const VirtioPciDeviceConfig& config, std::span<std::uint8_t> guestRam,
        MsiController* msi, EventController* events = nullptr);
    virtual ~VirtioPciDevice() = default;

    [[nodiscard]] std::uint64_t driverFeatures() const { return m_driverFeatures; }
    [[nodiscard]] VirtQueue& queue(std::uint16_t index) { return m_queues[index]; }
    [[nodiscard]] std::uint16_t queueCount() const { return static_cast<std::uint16_t>(m_queues.size()); }
    [[nodiscard]] std::span<std::uint8_t> guestRam() const { return m_guestRam; }
    [[nodiscard]] EventController* eventController() const { return m_events; }
    [[nodiscard]] std::uint64_t queueNotifyAddress(std::uint16_t queueIndex) const;

    // Raise this queue's interrupt from a context that already holds the queue's
    // lock (i.e. from inside processQueue).
    void raiseQueueInterrupt(std::uint16_t queueIndex);

    // Publish a finished request to the used ring and interrupt as needed. Safe to
    // call from any thread (e.g. a BlockPool completion); takes the queue and irq
    // locks internally, so it must NOT be called while already holding the queue
    // lock.
    void completeRequest(std::uint16_t queueIndex, const VirtQueueRequest& request, std::uint32_t length);

    // Run fn under exclusive access to queue index's ring state. Used by device
    // worker threads that touch a queue outside the notification path.
    template <typename Fn>
    void withQueue(std::uint16_t index, Fn&& fn)
    {
        if (index >= m_queueLocks.size())
            return;
        std::lock_guard queueLock(*m_queueLocks[index]);
        fn();
    }

    [[nodiscard]] virtual std::uint64_t deviceConfigRead(std::uint64_t offset, std::uint8_t size) const = 0;
    virtual void deviceConfigWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value);
    virtual void resetDevice();
    virtual void resetQueue(std::uint16_t queueIndex);
    virtual void beforeQueueKick(std::uint16_t queueIndex);
    [[nodiscard]] virtual bool queueKickOffloaded(std::uint16_t queueIndex) const;
    virtual void processQueue(std::uint16_t queueIndex, VirtQueue& queue) = 0;

    // The address/data pair to inject for an MSI-X vector.
    struct MsiMessage {
        std::uint64_t address { 0 };
        std::uint32_t data { 0 };
    };

    [[nodiscard]] std::optional<MsiMessage> queueMsiMessage(std::uint16_t queueIndex) const;

private:
    static constexpr std::uint64_t CommonCfgOffset = 0x0000;
    static constexpr std::uint64_t NotifyOffset = 0x1000;
    static constexpr std::uint64_t IsrOffset = 0x2000;
    static constexpr std::uint64_t DeviceCfgOffset = 0x3000;
    static constexpr std::uint64_t MsixTableOffset = 0x4000;
    static constexpr std::uint64_t MsixPbaOffset = 0x5000;
    static constexpr std::uint8_t ModernBarIndex = 0;
    static constexpr std::uint32_t NotifyMultiplier = 4;
    static constexpr std::uint16_t NoMsixVector = 0xffff;

    void kickQueue(std::uint16_t queueIndex);
    [[nodiscard]] std::uint64_t commonRead(std::uint64_t offset, std::uint8_t size) const;
    void commonWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value);
    [[nodiscard]] VirtQueue* selectedQueue();
    [[nodiscard]] const VirtQueue* selectedQueue() const;
    [[nodiscard]] std::unique_lock<std::mutex> lockSelectedQueue() const;
    void resetTransport();
    void refreshMsixState();

    [[nodiscard]] std::uint64_t msixTableRead(std::uint64_t offset, std::uint8_t size) const;
    void msixTableWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value);
    [[nodiscard]] std::uint64_t pbaRead(std::uint64_t offset, std::uint8_t size) const;
    [[nodiscard]] std::uint32_t msixEntryDword(std::uint16_t vector, std::uint8_t dword) const;
    [[nodiscard]] bool msixVectorMasked(std::uint16_t vector) const;

    // Under m_irqMutex, decide whether vector should fire now: returns its message
    // to signal, or std::nullopt if it is disabled/masked (in which case it is
    // pended in the PBA). The actual ioctl is issued by the caller outside the
    // lock so per-queue completions inject in parallel.
    [[nodiscard]] std::optional<MsiMessage> prepareInterrupt(std::uint16_t vector);
    void deliverQueueInterrupt(std::uint16_t queueIndex);
    void deliverInterrupt(std::uint16_t vector);
    void deliverPending(std::uint16_t vector);

    std::span<std::uint8_t> m_guestRam;
    PciConfigSpace m_configSpace;
    std::vector<VirtQueue> m_queues;
    std::vector<std::unique_ptr<std::mutex>> m_queueLocks;
    MsiController* m_msi { nullptr };

    mutable std::mutex m_transportMutex; // Control plane: common config registers + m_configSpace.
    mutable std::mutex m_irqMutex; // Interrupt plane: MSI-X table/PBA, ISR, queue vectors.

    std::vector<std::uint8_t> m_msixTable;
    std::vector<std::uint8_t> m_msixPba;
    std::vector<std::uint16_t> m_queueVectors;
    std::uint16_t m_msixTableSize { 0 };
    std::uint16_t m_configVector { NoMsixVector };
    std::atomic_bool m_msixEnabled { false };
    std::atomic_bool m_msixFunctionMasked { false };
    std::uint64_t m_deviceFeatures { 0 };
    std::uint32_t m_deviceFeatureSelect { 0 };
    std::uint32_t m_driverFeatureSelect { 0 };
    std::uint64_t m_driverFeatures { 0 };
    std::uint16_t m_queueSelect { 0 };
    std::uint8_t m_deviceStatus { 0 };
    std::uint8_t m_configGeneration { 0 };
    std::uint64_t m_modernBarBase { 0 };
    EventController* m_events { nullptr };
    std::uint8_t m_isrStatus { 0 };
};

} // namespace tinyvmm
