#pragma once

#include "core/IoBus.h"
#include "core/MmioBus.h"
#include "platform/GuestIoDispatcher.h"

#include <cstdint>

namespace tinyvmm {

// Core-side implementation of the platform GuestIoDispatcher contract. It adapts
// a trapped vCPU access into a lookup on the port-I/O and MMIO device buses,
// which is the only place the engine bridges the platform backend to the device
// model.
class GuestIoRouter final : public GuestIoDispatcher {
public:
    GuestIoRouter(IoBus& ioBus, MmioBus& mmioBus)
        : m_ioBus(ioBus)
        , m_mmioBus(mmioBus)
    {
    }

    [[nodiscard]] std::uint32_t ioRead(std::uint16_t port, std::uint8_t size) override
    {
        return m_ioBus.read(port, size);
    }

    void ioWrite(std::uint16_t port, std::uint8_t size, std::uint32_t value) override
    {
        m_ioBus.write(port, size, value);
    }

    [[nodiscard]] bool mmioRead(std::uint64_t address, std::uint8_t size, std::uint64_t& value) override
    {
        return m_mmioBus.tryRead(address, size, value);
    }

    [[nodiscard]] bool mmioWrite(std::uint64_t address, std::uint8_t size, std::uint64_t value) override
    {
        return m_mmioBus.tryWrite(address, size, value);
    }

private:
    IoBus& m_ioBus;
    MmioBus& m_mmioBus;
};

} // namespace tinyvmm
