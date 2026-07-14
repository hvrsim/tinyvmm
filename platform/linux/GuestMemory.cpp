#include "platform/GuestMemory.h"

#include <stdexcept>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tinyvmm {

GuestMemory::GuestMemory(std::size_t sizeBytes)
    : m_size(sizeBytes)
{
    if (sizeBytes == 0)
        throw std::invalid_argument("GuestMemory size must be non-zero");

    void* mapping = mmap(nullptr, sizeBytes, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (mapping == MAP_FAILED)
        throw std::runtime_error("mmap failed to reserve guest memory");
    m_hostData = static_cast<std::uint8_t*>(mapping);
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
    munmap(m_hostData, m_size);
    m_hostData = nullptr;
}

MappedFile::MappedFile(std::string_view path)
    : m_path(path)
{
    int fd = ::open(m_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        throw std::runtime_error("cannot open firmware file: " + m_path);

    struct stat status {};
    if (::fstat(fd, &status) < 0 || status.st_size <= 0) {
        ::close(fd);
        throw std::runtime_error("cannot size firmware file: " + m_path);
    }

    void* mapping = ::mmap(nullptr, static_cast<std::size_t>(status.st_size),
        PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (mapping == MAP_FAILED)
        throw std::runtime_error("cannot map firmware file: " + m_path);
    m_hostData = static_cast<std::uint8_t*>(mapping);
    m_size = static_cast<std::size_t>(status.st_size);
}

MappedFile::~MappedFile()
{
    release();
}

MappedFile::MappedFile(MappedFile&& other) noexcept
    : m_path(std::move(other.m_path))
    , m_hostData(std::exchange(other.m_hostData, nullptr))
    , m_size(std::exchange(other.m_size, 0))
{
}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept
{
    if (this != &other) {
        release();
        m_path = std::move(other.m_path);
        m_hostData = std::exchange(other.m_hostData, nullptr);
        m_size = std::exchange(other.m_size, 0);
    }
    return *this;
}

void MappedFile::release() noexcept
{
    if (!m_hostData)
        return;
    ::munmap(m_hostData, m_size);
    m_hostData = nullptr;
}

} // namespace tinyvmm
