#include "core/MappedFile.h"

#include <stdexcept>
#include <utility>

#if defined(_WIN32)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace tinyvmm {

MappedFile::MappedFile(std::string_view path)
    : m_path(path)
{
#if defined(_WIN32)
    HANDLE file = CreateFileA(m_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        throw std::runtime_error("cannot open firmware file: " + m_path);

    LARGE_INTEGER fileSize {};
    if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart == 0) {
        CloseHandle(file);
        throw std::runtime_error("cannot size firmware file: " + m_path);
    }

    HANDLE mapping = CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(file);
    if (!mapping)
        throw std::runtime_error("cannot map firmware file: " + m_path);

    void* view = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(mapping);
    if (!view)
        throw std::runtime_error("cannot map view of firmware file: " + m_path);

    m_hostData = static_cast<std::uint8_t*>(view);
    m_size = static_cast<std::size_t>(fileSize.QuadPart);
#else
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
#endif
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
#if defined(_WIN32)
    UnmapViewOfFile(m_hostData);
#else
    ::munmap(m_hostData, m_size);
#endif
    m_hostData = nullptr;
}

} // namespace tinyvmm
