#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace tinyvmm {

class GuestMemory;

// Parses an ELF image that supports the PVH boot protocol and loads it into guest
// memory. A PVH image carries a PT_NOTE with name "Xen" and type
// XenElfNotePhys32Entry, whose descriptor is the 32-bit physical entry point.
//
// The referenced ELF bytes must outlive the PvhImage (typically a MappedFile).
class PvhImage {
public:
    explicit PvhImage(std::span<const std::uint8_t> elf);

    // True if this is a valid x86-64 ELF exposing a PVH entry point.
    [[nodiscard]] bool isPvh() const { return m_entryPoint.has_value(); }

    // The 32-bit physical entry point. Only valid when isPvh() is true.
    [[nodiscard]] std::uint32_t entryPoint() const { return m_entryPoint.value_or(0); }

    // Copies every PT_LOAD segment to its physical address in guest memory.
    // Throws std::exception if a segment falls outside guest RAM.
    void loadInto(GuestMemory& memory) const;

    // The highest guest physical address touched by any PT_LOAD segment
    // (max paddr + memsz), i.e. one past the end of the loaded kernel. Returns 0
    // for an image with no loadable segments.
    [[nodiscard]] std::uint64_t highestLoadAddress() const;

private:
    void parse();

    std::span<const std::uint8_t> m_elf;
    std::optional<std::uint32_t> m_entryPoint;
};

// The PVH / x86-HVM direct boot protocol (Xen "start info"). These structures are
// an ABI shared with the guest firmware/kernel: the VMM fills them in guest RAM
// and the PVH entry point reads them. The layout is reimplemented from the
// canonical definition in QEMU's include/hw/xen/start_info.h, so field order and
// sizes must match the specification exactly (verified by the static_asserts
// below). We never copy firmware source; only this stable wire format.

// hvm_start_info.magic, "xEn3" with the 0x80 bit of 'E' set.
inline constexpr std::uint32_t HvmStartMagic = 0x336ec578;

// Version 1 is the first to carry the memory map (memmapPaddr/memmapEntries).
inline constexpr std::uint32_t HvmStartInfoVersion = 1;

// PVH entry point note: an ELF PT_NOTE with name "Xen" and this type holds the
// 32-bit physical entry address the VMM jumps to.
inline constexpr std::uint32_t XenElfNotePhys32Entry = 18;

// hvm_memmap_table_entry.type values (a subset of the E820 memory types).
enum class MemmapType : std::uint32_t {
    Ram = 1,
    Reserved = 2,
    AcpiReclaimable = 3,
    AcpiNvs = 4,
    Unusable = 5,
};

struct HvmMemmapTableEntry {
    std::uint64_t addr;
    std::uint64_t size;
    std::uint32_t type;
    std::uint32_t reserved;
};

struct HvmModlistEntry {
    std::uint64_t paddr;
    std::uint64_t size;
    std::uint64_t cmdlinePaddr;
    std::uint64_t reserved;
};

struct HvmStartInfo {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t flags;
    std::uint32_t nrModules;
    std::uint64_t modlistPaddr;
    std::uint64_t cmdlinePaddr;
    std::uint64_t rsdpPaddr;
    std::uint64_t memmapPaddr;
    std::uint32_t memmapEntries;
    std::uint32_t reserved;
};

static_assert(sizeof(HvmMemmapTableEntry) == 24, "hvm_memmap_table_entry ABI");
static_assert(sizeof(HvmModlistEntry) == 32, "hvm_modlist_entry ABI");
static_assert(sizeof(HvmStartInfo) == 56, "hvm_start_info ABI");
static_assert(offsetof(HvmStartInfo, rsdpPaddr) == 32, "hvm_start_info.rsdp_paddr ABI");
static_assert(offsetof(HvmStartInfo, memmapPaddr) == 40, "hvm_start_info.memmap_paddr ABI");
static_assert(offsetof(HvmStartInfo, memmapEntries) == 48, "hvm_start_info.memmap_entries ABI");

} // namespace tinyvmm
