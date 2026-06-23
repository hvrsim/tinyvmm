#include "core/GuestMemory.h"

#include <stdexcept>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/mman.h>
#endif

namespace tinyvmm {

GuestMemory::GuestMemory(std::size_t sizeBytes)
    : m_size(sizeBytes)
{
    if (sizeBytes == 0)
        throw std::invalid_argument("GuestMemory size must be non-zero");

#if defined(_WIN32)
    m_hostData = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, sizeBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!m_hostData)
        throw std::runtime_error("VirtualAlloc failed to reserve guest memory");
#else
    void* mapping = mmap(nullptr, sizeBytes, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mapping == MAP_FAILED)
        throw std::runtime_error("mmap failed to reserve guest memory");
    m_hostData = static_cast<std::uint8_t*>(mapping);
#endif
}

GuestMemory::~GuestMemory()
{
    release();
}

GuestMemory::GuestMemory(GuestMemory&& other) noexcept
    : m_hostData(std::exchange(other.m_hostData, nullptr))
    , m_size(std::exchange(other.m_size, 0))
    , m_guestBase(std::exchange(other.m_guestBase, 0))
{
}

GuestMemory& GuestMemory::operator=(GuestMemory&& other) noexcept
{
    if (this != &other) {
        release();
        m_hostData = std::exchange(other.m_hostData, nullptr);
        m_size = std::exchange(other.m_size, 0);
        m_guestBase = std::exchange(other.m_guestBase, 0);
    }
    return *this;
}

void GuestMemory::release() noexcept
{
    if (!m_hostData)
        return;
#if defined(_WIN32)
    VirtualFree(m_hostData, 0, MEM_RELEASE);
#else
    munmap(m_hostData, m_size);
#endif
    m_hostData = nullptr;
}

} // namespace tinyvmm
