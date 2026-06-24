#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace tinyvmm {

// A minimal ACPI Machine Language (AML) emitter, sufficient to build the DSDT
// tinyvmm hands the guest. The encodings mirror the rust-vmm `aml` crate used by
// cloud-hypervisor and Firecracker; objects are built bottom-up (children first)
// so enclosing PkgLengths can be computed.
class AmlBuilder {
public:
    [[nodiscard]] std::span<const std::uint8_t> bytes() const { return m_bytes; }
    [[nodiscard]] std::size_t size() const { return m_bytes.size(); }

    // Encodes an integer using the smallest AML constant/prefix form.
    void integer(std::uint64_t value);

    // Named objects: Name (Path, <value>).
    void nameInteger(std::string_view path, std::uint64_t value);
    void nameEisaId(std::string_view path, std::string_view id);
    void nameResourceTemplate(std::string_view path, const AmlBuilder& resources);
    void namePackage(std::string_view path, std::span<const std::uint64_t> elements);

    // Device (Path) { <body> }.
    void device(std::string_view path, const AmlBuilder& body);
    // Scope (Path) { <body> }.
    void scope(std::string_view path, const AmlBuilder& body);

    // Resource descriptors, valid only inside a ResourceTemplate buffer.
    void wordBusNumber(std::uint16_t min, std::uint16_t max);
    void ioPort(std::uint16_t min, std::uint16_t max, std::uint8_t alignment, std::uint8_t length);
    void memory32Fixed(bool readWrite, std::uint32_t base, std::uint32_t length);
    void dwordMemory(std::uint32_t min, std::uint32_t max);
    void qwordMemory(std::uint64_t min, std::uint64_t max);
    void wordIo(std::uint16_t min, std::uint16_t max);
    void irqNoFlags(std::uint8_t irq);

private:
    void appendByte(std::uint8_t value) { m_bytes.push_back(value); }
    void appendBytes(std::span<const std::uint8_t> bytes);
    void appendNameString(std::string_view path);
    void appendResourceTemplate(const AmlBuilder& resources);
    void appendEisaId(std::string_view id);
    void appendPackage(std::span<const std::uint64_t> elements);

    [[nodiscard]] static std::vector<std::uint8_t> encodeInteger(std::uint64_t value);
    [[nodiscard]] static std::vector<std::uint8_t> encodeNameString(std::string_view path);
    [[nodiscard]] static std::vector<std::uint8_t> encodePackageLength(std::size_t length);

    std::vector<std::uint8_t> m_bytes;
};

} // namespace tinyvmm
