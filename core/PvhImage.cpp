#include "core/PvhImage.h"

#include "platform/GuestMemory.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace tinyvmm {

namespace {

    // Minimal ELF64 definitions (defined locally so the loader builds on every host,
    // not just those with <elf.h>). Only the fields the PVH loader needs are used.
    struct Elf64Header {
        std::uint8_t ident[16];
        std::uint16_t type;
        std::uint16_t machine;
        std::uint32_t version;
        std::uint64_t entry;
        std::uint64_t phoff;
        std::uint64_t shoff;
        std::uint32_t flags;
        std::uint16_t ehsize;
        std::uint16_t phentsize;
        std::uint16_t phnum;
        std::uint16_t shentsize;
        std::uint16_t shnum;
        std::uint16_t shstrndx;
    };

    struct Elf64ProgramHeader {
        std::uint32_t type;
        std::uint32_t flags;
        std::uint64_t offset;
        std::uint64_t vaddr;
        std::uint64_t paddr;
        std::uint64_t filesz;
        std::uint64_t memsz;
        std::uint64_t align;
    };

    constexpr std::uint32_t ProgramTypeLoad = 1;
    constexpr std::uint32_t ProgramTypeNote = 4;
    constexpr std::uint16_t MachineI386 = 3;
    constexpr std::uint16_t MachineX86_64 = 62;
    constexpr std::uint8_t ElfClass64 = 2;
    constexpr std::uint8_t ElfDataLittleEndian = 1;

    // Reads a trivially-copyable value from the ELF byte span at a given offset,
    // returning false on an out-of-bounds read (handles unaligned data safely).
    template <typename T>
    bool readAt(std::span<const std::uint8_t> bytes, std::size_t offset, T& out)
    {
        if (offset > bytes.size() || bytes.size() - offset < sizeof(T))
            return false;
        std::memcpy(&out, bytes.data() + offset, sizeof(T));
        return true;
    }

    bool readProgramHeader(std::span<const std::uint8_t> bytes, const Elf64Header& header,
        std::uint16_t index, Elf64ProgramHeader& out)
    {
        if (header.phoff > bytes.size())
            return false;
        const std::uint64_t relativeOffset = static_cast<std::uint64_t>(index) * header.phentsize;
        if (relativeOffset > bytes.size() - static_cast<std::size_t>(header.phoff))
            return false;
        return readAt(bytes, static_cast<std::size_t>(header.phoff + relativeOffset), out);
    }

    constexpr std::uint64_t alignUp4(std::uint64_t value)
    {
        return (value + 3) & ~std::uint64_t { 3 };
    }

} // namespace

PvhImage::PvhImage(std::span<const std::uint8_t> elf)
    : m_elf(elf)
{
    parse();
}

void PvhImage::parse()
{
    Elf64Header header {};
    if (!readAt(m_elf, 0, header))
        return;

    if (std::memcmp(header.ident, "\x7f"
                                  "ELF",
            4)
        != 0)
        return;
    if (header.ident[4] != ElfClass64 || header.ident[5] != ElfDataLittleEndian)
        return;
    if (header.machine != MachineX86_64 && header.machine != MachineI386)
        return;
    if (header.phentsize < sizeof(Elf64ProgramHeader))
        return;

    for (std::uint16_t i = 0; i < header.phnum; ++i) {
        Elf64ProgramHeader phdr {};
        if (!readProgramHeader(m_elf, header, i, phdr))
            return;
        if (phdr.type != ProgramTypeNote)
            continue;
        if (phdr.offset > m_elf.size() || phdr.filesz > m_elf.size() - phdr.offset)
            return;

        // Scan the note segment for the Xen PVH entry note.
        std::uint64_t cursor = phdr.offset;
        const std::uint64_t end = phdr.offset + phdr.filesz;
        while (cursor <= end && end - cursor >= 12) {
            std::uint32_t nameSize = 0;
            std::uint32_t descSize = 0;
            std::uint32_t noteType = 0;
            if (!readAt(m_elf, cursor, nameSize) || !readAt(m_elf, cursor + 4, descSize)
                || !readAt(m_elf, cursor + 8, noteType))
                return;

            const std::uint64_t nameOffset = cursor + 12;
            const std::uint64_t paddedNameSize = alignUp4(nameSize);
            if (paddedNameSize > end - nameOffset)
                return;
            const std::uint64_t descOffset = nameOffset + paddedNameSize;
            const std::uint64_t paddedDescSize = alignUp4(descSize);
            if (paddedDescSize > end - descOffset)
                return;
            const std::uint64_t nextNote = descOffset + paddedDescSize;

            const bool isXen = nameSize == 4
                && std::memcmp(m_elf.data() + nameOffset, "Xen", 4) == 0;
            if (isXen && noteType == XenElfNotePhys32Entry && descSize >= 4) {
                std::uint32_t entry = 0;
                if (readAt(m_elf, descOffset, entry))
                    m_entryPoint = entry;
                return;
            }
            cursor = nextNote;
        }
    }
}

void PvhImage::loadInto(GuestMemory& memory) const
{
    Elf64Header header {};
    if (!readAt(m_elf, 0, header))
        throw std::runtime_error("invalid PVH ELF image");

    std::uint8_t* ram = memory.hostData();
    const std::size_t ramSize = memory.size();
    for (std::uint16_t i = 0; i < header.phnum; ++i) {
        Elf64ProgramHeader phdr {};
        if (!readProgramHeader(m_elf, header, i, phdr))
            throw std::runtime_error("truncated PVH ELF program header");
        if (phdr.type != ProgramTypeLoad || phdr.memsz == 0)
            continue;

        if (phdr.paddr > ramSize || phdr.memsz > ramSize - phdr.paddr)
            throw std::out_of_range("PVH segment does not fit in guest RAM");
        if (phdr.filesz > phdr.memsz || phdr.offset > m_elf.size()
            || phdr.filesz > m_elf.size() - phdr.offset)
            throw std::runtime_error("malformed PVH ELF segment");

        std::memcpy(ram + phdr.paddr, m_elf.data() + phdr.offset, phdr.filesz);
        // Zero the BSS tail (memsz beyond filesz).
        if (phdr.memsz > phdr.filesz)
            std::memset(ram + phdr.paddr + phdr.filesz, 0, phdr.memsz - phdr.filesz);
    }
}

std::uint64_t PvhImage::highestLoadAddress() const
{
    Elf64Header header {};
    if (!readAt(m_elf, 0, header))
        return 0;

    std::uint64_t end = 0;
    for (std::uint16_t i = 0; i < header.phnum; ++i) {
        Elf64ProgramHeader phdr {};
        if (!readProgramHeader(m_elf, header, i, phdr))
            break;
        if (phdr.type != ProgramTypeLoad || phdr.memsz == 0)
            continue;
        if (phdr.paddr > std::numeric_limits<std::uint64_t>::max() - phdr.memsz)
            return std::numeric_limits<std::uint64_t>::max();
        end = std::max(end, phdr.paddr + phdr.memsz);
    }
    return end;
}

} // namespace tinyvmm
