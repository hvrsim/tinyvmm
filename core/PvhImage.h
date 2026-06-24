#pragma once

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

} // namespace tinyvmm
