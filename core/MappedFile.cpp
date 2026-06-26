#include "core/MappedFile.h"

#include <stdexcept>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tinyvmm {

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
