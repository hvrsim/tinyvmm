#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace tinyvmm {

class NetworkBackend {
public:
    virtual ~NetworkBackend() = default;

    NetworkBackend(const NetworkBackend&) = delete;
    NetworkBackend& operator=(const NetworkBackend&) = delete;

    [[nodiscard]] virtual std::string_view name() const = 0;
    [[nodiscard]] virtual int descriptor() const = 0;
    [[nodiscard]] virtual std::uint16_t virtioNetHeaderSize() const = 0;
    [[nodiscard]] virtual std::size_t read(std::span<std::uint8_t> packet) = 0;
    [[nodiscard]] virtual bool write(std::span<const std::uint8_t> packet) = 0;

protected:
    NetworkBackend() = default;
};

[[nodiscard]] std::unique_ptr<NetworkBackend> createTapNetworkBackend(std::string_view interfaceName);

} // namespace tinyvmm
