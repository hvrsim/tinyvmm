#pragma once

#include "core/MmioDevice.h"
#include "core/PciConfigSpace.h"
#include "core/PciDevice.h"
#include "devices/virtio/VirtQueue.h"

#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

namespace tinyvmm {

class MsiController;

struct VirtioPciDeviceConfig {
    std::uint16_t virtioDeviceId { 0 };
    std::uint8_t classCode { 0 };
    std::uint8_t subclass { 0 };
    std::uint8_t programmingInterface { 0 };
    std::uint16_t queueCount { 1 };
    std::uint16_t queueSize { 256 };
    std::uint64_t deviceFeatures { 0 };
    std::uint32_t deviceConfigSize { 0x1000 };
};

class VirtioPciDevice : public PciDevice, public MmioDevice {
public:
    static constexpr std::uint16_t PciVendorId = 0x1af4;
    static constexpr std::uint64_t BarSize = 0x8000;

    [[nodiscard]] std::uint32_t configRead(std::uint16_t offset, std::uint8_t size) override;
    void configWrite(std::uint16_t offset, std::uint8_t size, std::uint32_t value) override;
    [[nodiscard]] std::uint8_t barCount() const override { return m_configSpace.barCount(); }
    [[nodiscard]] PciBar bar(std::uint8_t index) const override { return m_configSpace.bar(index); }
    void setBarBase(std::uint8_t index, std::uint64_t base) override { m_configSpace.setBarBase(index, base); }
    [[nodiscard]] bool ioSpaceEnabled() const override { return m_configSpace.ioSpaceEnabled(); }
    [[nodiscard]] bool memorySpaceEnabled() const override { return m_configSpace.memorySpaceEnabled(); }
    [[nodiscard]] bool busMasterEnabled() const override { return m_configSpace.busMasterEnabled(); }

    [[nodiscard]] std::uint64_t mmioRead(std::uint64_t offset, std::uint8_t size) override;
    void mmioWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value) override;

protected:
    VirtioPciDevice(const VirtioPciDeviceConfig& config, std::span<std::uint8_t> guestRam, MsiController* msi);
    virtual ~VirtioPciDevice() = default;

    [[nodiscard]] std::uint64_t driverFeatures() const { return m_driverFeatures; }
    [[nodiscard]] VirtQueue& queue(std::uint16_t index) { return m_queues[index]; }
    [[nodiscard]] std::recursive_mutex& transportMutex() const { return m_transportMutex; }
    void raiseQueueInterrupt(std::uint16_t queueIndex);

    [[nodiscard]] virtual std::uint64_t deviceConfigRead(std::uint64_t offset, std::uint8_t size) const = 0;
    virtual void deviceConfigWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value);
    virtual void resetDevice();
    virtual void resetQueue(std::uint16_t queueIndex);
    virtual void processQueue(std::uint16_t queueIndex, VirtQueue& queue) = 0;

private:
    static constexpr std::uint64_t CommonCfgOffset = 0x0000;
    static constexpr std::uint64_t NotifyOffset = 0x1000;
    static constexpr std::uint64_t IsrOffset = 0x2000;
    static constexpr std::uint64_t DeviceCfgOffset = 0x3000;
    static constexpr std::uint64_t MsixTableOffset = 0x4000;
    static constexpr std::uint64_t MsixPbaOffset = 0x5000;
    static constexpr std::uint8_t ModernBarIndex = 0;
    static constexpr std::uint16_t NoMsixVector = 0xffff;

    [[nodiscard]] std::uint64_t commonRead(std::uint64_t offset, std::uint8_t size) const;
    void commonWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value);
    [[nodiscard]] VirtQueue* selectedQueue();
    [[nodiscard]] const VirtQueue* selectedQueue() const;
    void resetTransport();

    [[nodiscard]] std::uint64_t msixTableRead(std::uint64_t offset, std::uint8_t size) const;
    void msixTableWrite(std::uint64_t offset, std::uint8_t size, std::uint64_t value);
    [[nodiscard]] std::uint64_t pbaRead(std::uint64_t offset, std::uint8_t size) const;
    [[nodiscard]] std::uint32_t msixEntryDword(std::uint16_t vector, std::uint8_t dword) const;
    [[nodiscard]] bool msixVectorMasked(std::uint16_t vector) const;
    void deliverInterrupt(std::uint16_t vector);
    void deliverPending(std::uint16_t vector);

    PciConfigSpace m_configSpace;
    std::vector<VirtQueue> m_queues;
    MsiController* m_msi { nullptr };
    mutable std::recursive_mutex m_transportMutex;
    std::vector<std::uint8_t> m_msixTable;
    std::vector<std::uint8_t> m_msixPba;
    std::vector<std::uint16_t> m_queueVectors;
    std::uint16_t m_msixTableSize { 0 };
    std::uint16_t m_configVector { NoMsixVector };
    std::uint64_t m_deviceFeatures { 0 };
    std::uint32_t m_deviceFeatureSelect { 0 };
    std::uint32_t m_driverFeatureSelect { 0 };
    std::uint64_t m_driverFeatures { 0 };
    std::uint16_t m_queueSelect { 0 };
    std::uint8_t m_deviceStatus { 0 };
    std::uint8_t m_configGeneration { 0 };
    std::uint8_t m_isrStatus { 0 };
};

} // namespace tinyvmm
