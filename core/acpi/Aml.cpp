#include "core/acpi/Aml.h"

#include <array>
#include <stdexcept>

namespace tinyvmm {

namespace {

    constexpr std::uint8_t ZeroOp = 0x00;
    constexpr std::uint8_t OneOp = 0x01;
    constexpr std::uint8_t BytePrefix = 0x0a;
    constexpr std::uint8_t WordPrefix = 0x0b;
    constexpr std::uint8_t DWordPrefix = 0x0c;
    constexpr std::uint8_t QWordPrefix = 0x0e;
    constexpr std::uint8_t NameOp = 0x08;
    constexpr std::uint8_t ScopeOp = 0x10;
    constexpr std::uint8_t BufferOp = 0x11;
    constexpr std::uint8_t PackageOp = 0x12;
    constexpr std::uint8_t DualNamePrefix = 0x2e;
    constexpr std::uint8_t MultiNamePrefix = 0x2f;
    constexpr std::uint8_t ExtOpPrefix = 0x5b;
    constexpr std::uint8_t DeviceOp = 0x82;

    constexpr std::uint8_t IoPortDesc = 0x47;
    constexpr std::uint8_t IrqNoFlagsDesc = 0x22;
    constexpr std::uint8_t EndTag = 0x79;
    constexpr std::uint8_t Memory32FixedDesc = 0x86;
    constexpr std::uint8_t DWordAddrSpaceDesc = 0x87;
    constexpr std::uint8_t WordAddrSpaceDesc = 0x88;
    constexpr std::uint8_t QWordAddrSpaceDesc = 0x8a;

    constexpr std::uint8_t AddressSpaceTypeMemory = 0;
    constexpr std::uint8_t AddressSpaceTypeIo = 1;
    constexpr std::uint8_t AddressSpaceTypeBusNumber = 2;

    // Min Fixed | Max Fixed in the address-space descriptor general flags.
    constexpr std::uint8_t AddressSpaceGeneralFlags = (1u << 2) | (1u << 3);

    constexpr std::uint8_t NameCharBase = 0x40; // '@'; 'A' encodes as 1.

    std::uint8_t hexDigit(char c)
    {
        if (c >= '0' && c <= '9')
            return static_cast<std::uint8_t>(c - '0');
        if (c >= 'A' && c <= 'F')
            return static_cast<std::uint8_t>(c - 'A' + 10);
        throw std::invalid_argument("invalid EISA id hex digit");
    }

} // namespace

void AmlBuilder::appendBytes(std::span<const std::uint8_t> bytes)
{
    m_bytes.insert(m_bytes.end(), bytes.begin(), bytes.end());
}

std::vector<std::uint8_t> AmlBuilder::encodeInteger(std::uint64_t value)
{
    if (value == 0)
        return { ZeroOp };
    if (value == 1)
        return { OneOp };
    if (value <= 0xff)
        return { BytePrefix, static_cast<std::uint8_t>(value) };
    if (value <= 0xffff)
        return { WordPrefix, static_cast<std::uint8_t>(value), static_cast<std::uint8_t>(value >> 8) };
    if (value <= 0xffffffff) {
        std::vector<std::uint8_t> out { DWordPrefix };
        for (int i = 0; i < 4; ++i)
            out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
        return out;
    }
    std::vector<std::uint8_t> out { QWordPrefix };
    for (int i = 0; i < 8; ++i)
        out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
    return out;
}

void AmlBuilder::integer(std::uint64_t value)
{
    appendBytes(encodeInteger(value));
}

// NameString: optional RootChar, then 1 NameSeg, DualNamePrefix + 2 segs, or
// MultiNamePrefix + count + segs. Each segment is exactly four characters.
std::vector<std::uint8_t> AmlBuilder::encodeNameString(std::string_view path)
{
    std::vector<std::uint8_t> out;
    std::size_t offset = 0;
    if (!path.empty() && path.front() == '\\') {
        out.push_back('\\');
        offset = 1;
    }

    std::vector<std::string_view> segments;
    std::size_t start = offset;
    for (std::size_t i = offset; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '.') {
            segments.push_back(path.substr(start, i - start));
            start = i + 1;
        }
    }

    for (const std::string_view& segment : segments) {
        if (segment.size() != 4)
            throw std::invalid_argument("AML name segments must be four characters");
    }

    if (segments.size() == 2)
        out.push_back(DualNamePrefix);
    else if (segments.size() > 2) {
        out.push_back(MultiNamePrefix);
        out.push_back(static_cast<std::uint8_t>(segments.size()));
    }

    for (const std::string_view& segment : segments)
        out.insert(out.end(), segment.begin(), segment.end());
    return out;
}

void AmlBuilder::appendNameString(std::string_view path)
{
    appendBytes(encodeNameString(path));
}

// PkgLength: 1-4 bytes, inclusive of its own length (per the AML grammar).
std::vector<std::uint8_t> AmlBuilder::encodePackageLength(std::size_t length)
{
    std::size_t lengthBytes = 1;
    if (length + 1 >= (1u << 6))
        lengthBytes = (length + 2 < (1u << 12)) ? 2 : (length + 3 < (1u << 20) ? 3 : 4);

    const std::size_t total = length + lengthBytes;
    std::vector<std::uint8_t> out;
    if (lengthBytes == 1) {
        out.push_back(static_cast<std::uint8_t>(total));
        return out;
    }

    out.push_back(static_cast<std::uint8_t>(((lengthBytes - 1) << 6) | (total & 0x0f)));
    out.push_back(static_cast<std::uint8_t>(total >> 4));
    if (lengthBytes >= 3)
        out.push_back(static_cast<std::uint8_t>(total >> 12));
    if (lengthBytes >= 4)
        out.push_back(static_cast<std::uint8_t>(total >> 20));
    return out;
}

void AmlBuilder::appendEisaId(std::string_view id)
{
    if (id.size() != 7)
        throw std::invalid_argument("EISA id must be seven characters (UUUNNNN)");

    const std::uint32_t packed = (static_cast<std::uint32_t>(id[0] - NameCharBase) << 26)
        | (static_cast<std::uint32_t>(id[1] - NameCharBase) << 21)
        | (static_cast<std::uint32_t>(id[2] - NameCharBase) << 16)
        | (static_cast<std::uint32_t>(hexDigit(id[3])) << 12)
        | (static_cast<std::uint32_t>(hexDigit(id[4])) << 8)
        | (static_cast<std::uint32_t>(hexDigit(id[5])) << 4)
        | static_cast<std::uint32_t>(hexDigit(id[6]));

    // EISA ids are stored big-endian, so emit the bytes most-significant first.
    appendByte(DWordPrefix);
    for (int shift = 24; shift >= 0; shift -= 8)
        appendByte(static_cast<std::uint8_t>(packed >> shift));
}

void AmlBuilder::nameInteger(std::string_view path, std::uint64_t value)
{
    appendByte(NameOp);
    appendNameString(path);
    integer(value);
}

void AmlBuilder::nameEisaId(std::string_view path, std::string_view id)
{
    appendByte(NameOp);
    appendNameString(path);
    appendEisaId(id);
}

void AmlBuilder::appendResourceTemplate(const AmlBuilder& resources)
{
    std::vector<std::uint8_t> body;
    body.insert(body.end(), resources.m_bytes.begin(), resources.m_bytes.end());
    body.push_back(EndTag);
    body.push_back(0); // Resource template checksum: 0 means "assume valid".

    const std::vector<std::uint8_t> bufferLength = encodeInteger(body.size());
    const std::vector<std::uint8_t> pkgLength = encodePackageLength(body.size() + bufferLength.size());

    appendByte(BufferOp);
    appendBytes(pkgLength);
    appendBytes(bufferLength);
    appendBytes(body);
}

void AmlBuilder::nameResourceTemplate(std::string_view path, const AmlBuilder& resources)
{
    appendByte(NameOp);
    appendNameString(path);
    appendResourceTemplate(resources);
}

void AmlBuilder::appendPackage(std::span<const std::uint64_t> elements)
{
    std::vector<std::uint8_t> inner;
    inner.push_back(static_cast<std::uint8_t>(elements.size())); // NumElements (ByteData).
    for (std::uint64_t element : elements) {
        const std::vector<std::uint8_t> encoded = encodeInteger(element);
        inner.insert(inner.end(), encoded.begin(), encoded.end());
    }

    appendByte(PackageOp);
    appendBytes(encodePackageLength(inner.size()));
    appendBytes(inner);
}

void AmlBuilder::namePackage(std::string_view path, std::span<const std::uint64_t> elements)
{
    appendByte(NameOp);
    appendNameString(path);
    appendPackage(elements);
}

void AmlBuilder::device(std::string_view path, const AmlBuilder& body)
{
    std::vector<std::uint8_t> inner = encodeNameString(path);
    inner.insert(inner.end(), body.m_bytes.begin(), body.m_bytes.end());

    appendByte(ExtOpPrefix);
    appendByte(DeviceOp);
    appendBytes(encodePackageLength(inner.size()));
    appendBytes(inner);
}

void AmlBuilder::scope(std::string_view path, const AmlBuilder& body)
{
    std::vector<std::uint8_t> inner = encodeNameString(path);
    inner.insert(inner.end(), body.m_bytes.begin(), body.m_bytes.end());

    appendByte(ScopeOp);
    appendBytes(encodePackageLength(inner.size()));
    appendBytes(inner);
}

void AmlBuilder::wordBusNumber(std::uint16_t min, std::uint16_t max)
{
    appendByte(WordAddrSpaceDesc);
    const std::uint16_t length = 3 + 5 * sizeof(std::uint16_t);
    appendByte(static_cast<std::uint8_t>(length));
    appendByte(static_cast<std::uint8_t>(length >> 8));
    appendByte(AddressSpaceTypeBusNumber);
    appendByte(AddressSpaceGeneralFlags);
    appendByte(0); // Type-specific flags.

    const std::array<std::uint16_t, 5> fields { 0, min, max, 0, static_cast<std::uint16_t>(max - min + 1) };
    for (std::uint16_t field : fields) {
        appendByte(static_cast<std::uint8_t>(field));
        appendByte(static_cast<std::uint8_t>(field >> 8));
    }
}

void AmlBuilder::wordIo(std::uint16_t min, std::uint16_t max)
{
    appendByte(WordAddrSpaceDesc);
    const std::uint16_t length = 3 + 5 * sizeof(std::uint16_t);
    appendByte(static_cast<std::uint8_t>(length));
    appendByte(static_cast<std::uint8_t>(length >> 8));
    appendByte(AddressSpaceTypeIo);
    appendByte(AddressSpaceGeneralFlags);
    appendByte(3); // EntireRange.

    const std::array<std::uint16_t, 5> fields { 0, min, max, 0, static_cast<std::uint16_t>(max - min + 1) };
    for (std::uint16_t field : fields) {
        appendByte(static_cast<std::uint8_t>(field));
        appendByte(static_cast<std::uint8_t>(field >> 8));
    }
}

void AmlBuilder::dwordMemory(std::uint32_t min, std::uint32_t max)
{
    appendByte(DWordAddrSpaceDesc);
    const std::uint16_t length = 3 + 5 * sizeof(std::uint32_t);
    appendByte(static_cast<std::uint8_t>(length));
    appendByte(static_cast<std::uint8_t>(length >> 8));
    appendByte(AddressSpaceTypeMemory);
    appendByte(AddressSpaceGeneralFlags);
    appendByte(1); // NotCacheable, read/write.

    const std::array<std::uint32_t, 5> fields { 0, min, max, 0, max - min + 1 };
    for (std::uint32_t field : fields)
        for (int i = 0; i < 4; ++i)
            appendByte(static_cast<std::uint8_t>(field >> (8 * i)));
}

void AmlBuilder::qwordMemory(std::uint64_t min, std::uint64_t max)
{
    appendByte(QWordAddrSpaceDesc);
    const std::uint16_t length = 3 + 5 * sizeof(std::uint64_t);
    appendByte(static_cast<std::uint8_t>(length));
    appendByte(static_cast<std::uint8_t>(length >> 8));
    appendByte(AddressSpaceTypeMemory);
    appendByte(AddressSpaceGeneralFlags);
    appendByte(1); // NotCacheable, read/write.

    const std::array<std::uint64_t, 5> fields { 0, min, max, 0, max - min + 1 };
    for (std::uint64_t field : fields)
        for (int i = 0; i < 8; ++i)
            appendByte(static_cast<std::uint8_t>(field >> (8 * i)));
}

void AmlBuilder::memory32Fixed(bool readWrite, std::uint32_t base, std::uint32_t length)
{
    appendByte(Memory32FixedDesc);
    appendByte(9); // Length low byte.
    appendByte(0); // Length high byte.
    appendByte(readWrite ? 1 : 0);
    for (int i = 0; i < 4; ++i)
        appendByte(static_cast<std::uint8_t>(base >> (8 * i)));
    for (int i = 0; i < 4; ++i)
        appendByte(static_cast<std::uint8_t>(length >> (8 * i)));
}

void AmlBuilder::ioPort(std::uint16_t min, std::uint16_t max, std::uint8_t alignment, std::uint8_t length)
{
    appendByte(IoPortDesc);
    appendByte(1); // IODecode16.
    appendByte(static_cast<std::uint8_t>(min));
    appendByte(static_cast<std::uint8_t>(min >> 8));
    appendByte(static_cast<std::uint8_t>(max));
    appendByte(static_cast<std::uint8_t>(max >> 8));
    appendByte(alignment);
    appendByte(length);
}

void AmlBuilder::irqNoFlags(std::uint8_t irq)
{
    if (irq > 15)
        throw std::invalid_argument("AML IRQ descriptor supports only ISA IRQs 0-15");

    const std::uint16_t mask = static_cast<std::uint16_t>(1u << irq);
    appendByte(IrqNoFlagsDesc);
    appendByte(static_cast<std::uint8_t>(mask));
    appendByte(static_cast<std::uint8_t>(mask >> 8));
}

} // namespace tinyvmm
