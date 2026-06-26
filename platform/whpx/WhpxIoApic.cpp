#include "platform/whpx/WhpxIoApic.h"

#include "core/MsiController.h"

namespace tinyvmm {

namespace {

    // Redirection-table entry bit layout (Intel 82093AA, table 3-2).
    constexpr std::uint64_t EntryVectorMask = 0xff;
    constexpr unsigned EntryDeliveryModeShift = 8;
    constexpr unsigned EntryDestinationModeShift = 11;
    constexpr unsigned EntryDeliveryStatusShift = 12;
    constexpr unsigned EntryRemoteIrrShift = 14;
    constexpr unsigned EntryTriggerModeShift = 15;
    constexpr unsigned EntryMaskShift = 16;
    constexpr unsigned EntryDestinationShift = 56;

    // Read-only bits the guest may not set (delivery status, remote IRR).
    constexpr std::uint64_t EntryReadOnlyLowBits = (1ull << EntryDeliveryStatusShift) | (1ull << EntryRemoteIrrShift);

    constexpr std::uint32_t IoApicVersion = 0x11;

    // MSI compatibility message format (Intel SDM, "Message Address Register").
    constexpr std::uint64_t MsiAddressBase = 0xfee00000ull;

} // namespace

WhpxIoApic::WhpxIoApic(MsiController& msiController)
    : m_msiController(msiController)
{
    // Redirection entries come out of reset masked.
    for (std::uint64_t& entry : m_redirectionTable)
        entry = 1ull << EntryMaskShift;
}

std::uint64_t WhpxIoApic::mmioRead(std::uint64_t offset, std::uint8_t)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    switch (offset) {
    case IoRegSelOffset:
        return m_ioRegSel;
    case IoWinOffset:
        return readRegister(m_ioRegSel);
    default:
        return 0;
    }
}

void WhpxIoApic::mmioWrite(std::uint64_t offset, std::uint8_t, std::uint64_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    const auto word = static_cast<std::uint32_t>(value);
    switch (offset) {
    case IoRegSelOffset:
        m_ioRegSel = static_cast<std::uint8_t>(word);
        break;
    case IoWinOffset:
        writeRegister(m_ioRegSel, word);
        break;
    default:
        break;
    }
}

std::uint32_t WhpxIoApic::readRegister(std::uint8_t index) const
{
    switch (index) {
    case IoApicIdRegister:
    case IoApicArbitrationRegister:
        return static_cast<std::uint32_t>(m_id & 0xf) << 24;
    case IoApicVersionRegister:
        return IoApicVersion | (static_cast<std::uint32_t>(RedirectionEntryCount - 1) << 16);
    default:
        break;
    }

    if (index >= RedirectionTableBase) {
        const std::uint32_t relative = index - RedirectionTableBase;
        const std::uint32_t entryIndex = relative / 2;
        if (entryIndex >= RedirectionEntryCount)
            return 0;
        const std::uint64_t entry = m_redirectionTable[entryIndex];
        return static_cast<std::uint32_t>((relative & 1) ? (entry >> 32) : entry);
    }

    return 0;
}

void WhpxIoApic::writeRegister(std::uint8_t index, std::uint32_t value)
{
    if (index == IoApicIdRegister) {
        m_id = static_cast<std::uint8_t>((value >> 24) & 0xf);
        return;
    }
    if (index == IoApicVersionRegister || index == IoApicArbitrationRegister)
        return; // Read-only.

    if (index < RedirectionTableBase)
        return;

    const std::uint32_t relative = index - RedirectionTableBase;
    const std::uint32_t entryIndex = relative / 2;
    if (entryIndex >= RedirectionEntryCount)
        return;

    std::uint64_t& entry = m_redirectionTable[entryIndex];
    if (relative & 1) {
        entry = (entry & 0x00000000ffffffffull) | (static_cast<std::uint64_t>(value) << 32);
    } else {
        // Preserve the read-only Delivery Status (bit 12) and Remote IRR (bit 14)
        // across writes, exactly as cloud-hypervisor's IOAPIC does.
        const std::uint64_t preserved = entry & EntryReadOnlyLowBits;
        const std::uint64_t writable = static_cast<std::uint64_t>(value) & ~EntryReadOnlyLowBits;
        entry = (entry & 0xffffffff00000000ull) | preserved | writable;
    }
}

void WhpxIoApic::setIrqLine(std::uint8_t gsi, bool asserted)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (gsi >= RedirectionEntryCount)
        return;

    const bool wasAsserted = m_lineAsserted[gsi];
    m_lineAsserted[gsi] = asserted;
    if (!asserted)
        return;

    const std::uint64_t entry = m_redirectionTable[gsi];
    const bool levelTriggered = (entry >> EntryTriggerModeShift) & 1;
    if (levelTriggered) {
        // While the interrupt is in service (Remote IRR set) the IOAPIC holds
        // off re-delivery until the guest issues an EOI.
        if (!((entry >> EntryRemoteIrrShift) & 1))
            deliver(gsi);
    } else if (!wasAsserted) {
        deliver(gsi); // Edge-triggered: fire on the rising edge only.
    }
}

// Clears the Remote IRR bit of every level-triggered entry whose vector matches
// an EOI broadcast from the local APIC, and re-delivers if the line is still
// held asserted (mirrors cloud-hypervisor's Ioapic::end_of_interrupt).
void WhpxIoApic::endOfInterrupt(std::uint8_t vector)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    for (std::uint8_t gsi = 0; gsi < RedirectionEntryCount; ++gsi) {
        std::uint64_t& entry = m_redirectionTable[gsi];
        const bool levelTriggered = (entry >> EntryTriggerModeShift) & 1;
        if (!levelTriggered || (entry & EntryVectorMask) != vector)
            continue;

        entry &= ~(1ull << EntryRemoteIrrShift);
        if (m_lineAsserted[gsi])
            deliver(gsi);
    }
}

void WhpxIoApic::deliver(std::uint8_t gsi)
{
    std::uint64_t& entry = m_redirectionTable[gsi];
    if ((entry >> EntryMaskShift) & 1)
        return;

    const std::uint32_t vector = static_cast<std::uint32_t>(entry & EntryVectorMask);
    const std::uint32_t deliveryMode = static_cast<std::uint32_t>((entry >> EntryDeliveryModeShift) & 0x7);
    const std::uint32_t destinationMode = static_cast<std::uint32_t>((entry >> EntryDestinationModeShift) & 0x1);
    const std::uint32_t triggerMode = static_cast<std::uint32_t>((entry >> EntryTriggerModeShift) & 0x1);
    const std::uint32_t destination = static_cast<std::uint32_t>((entry >> EntryDestinationShift) & 0xff);

    // Synthesize the MSI message the redirection entry describes, following
    // cloud-hypervisor's Ioapic::update_entry: redirection hint set (bit 3) for
    // lowest-priority routing, destination mode in bit 2, destination in bits
    // 12-19; delivery mode, trigger mode and vector in the data word.
    constexpr std::uint32_t RedirectionHint = 1;
    const std::uint64_t address = MsiAddressBase
        | (static_cast<std::uint64_t>(destination) << 12)
        | (static_cast<std::uint64_t>(RedirectionHint) << 3)
        | (static_cast<std::uint64_t>(destinationMode) << 2);
    const std::uint32_t data = vector
        | (deliveryMode << 8)
        | (triggerMode << 15);

    if (triggerMode)
        entry |= 1ull << EntryRemoteIrrShift; // Level-triggered: in service until EOI.

    m_msiController.signalMsi(address, data);
}

} // namespace tinyvmm
