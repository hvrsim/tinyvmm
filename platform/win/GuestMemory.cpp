#include "platform/GuestMemory.h"

#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace tinyvmm {

namespace {

    [[nodiscard]] std::wstring widenUtf8(std::string_view text)
    {
        if (text.empty())
            return {};
        const int required = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            text.data(), static_cast<int>(text.size()), nullptr, 0);
        if (required <= 0)
            throw std::runtime_error("path is not valid UTF-8");
        std::wstring wide(static_cast<std::size_t>(required), L'\0');
        ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            text.data(), static_cast<int>(text.size()), wide.data(), required);
        return wide;
    }

    [[noreturn]] void throwLastError(const std::string& message)
    {
        throw std::runtime_error(message + " (Windows error " + std::to_string(::GetLastError()) + ")");
    }

} // namespace

GuestMemory::GuestMemory(std::size_t sizeBytes)
    : m_size(sizeBytes)
{
    if (sizeBytes == 0)
        throw std::invalid_argument("GuestMemory size must be non-zero");

    void* mapping = ::VirtualAlloc(nullptr, sizeBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!mapping)
        throwLastError("VirtualAlloc failed to reserve guest memory");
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
    ::VirtualFree(m_hostData, 0, MEM_RELEASE);
    m_hostData = nullptr;
}

MappedFile::MappedFile(std::string_view path)
    : m_path(path)
{
    const std::wstring widePath = widenUtf8(path);
    HANDLE file = ::CreateFileW(widePath.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        throwLastError("cannot open firmware file: " + m_path);

    LARGE_INTEGER size {};
    if (!::GetFileSizeEx(file, &size) || size.QuadPart <= 0) {
        ::CloseHandle(file);
        throwLastError("cannot size firmware file: " + m_path);
    }
    if (static_cast<unsigned long long>(size.QuadPart) > std::numeric_limits<std::size_t>::max()) {
        ::CloseHandle(file);
        throw std::runtime_error("firmware file is too large to map: " + m_path);
    }

    HANDLE mapping = ::CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    ::CloseHandle(file);
    if (!mapping)
        throwLastError("cannot create firmware file mapping: " + m_path);

    void* view = ::MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        ::CloseHandle(mapping);
        throwLastError("cannot map firmware file: " + m_path);
    }

    m_mappingHandle = mapping;
    m_hostData = static_cast<std::uint8_t*>(view);
    m_size = static_cast<std::size_t>(size.QuadPart);
}

MappedFile::~MappedFile()
{
    release();
}

MappedFile::MappedFile(MappedFile&& other) noexcept
    : m_path(std::move(other.m_path))
    , m_hostData(std::exchange(other.m_hostData, nullptr))
    , m_size(std::exchange(other.m_size, 0))
    , m_fileHandle(std::exchange(other.m_fileHandle, nullptr))
    , m_mappingHandle(std::exchange(other.m_mappingHandle, nullptr))
{
}

MappedFile& MappedFile::operator=(MappedFile&& other) noexcept
{
    if (this != &other) {
        release();
        m_path = std::move(other.m_path);
        m_hostData = std::exchange(other.m_hostData, nullptr);
        m_size = std::exchange(other.m_size, 0);
        m_fileHandle = std::exchange(other.m_fileHandle, nullptr);
        m_mappingHandle = std::exchange(other.m_mappingHandle, nullptr);
    }
    return *this;
}

void MappedFile::release() noexcept
{
    if (m_hostData) {
        ::UnmapViewOfFile(m_hostData);
        m_hostData = nullptr;
    }
    if (m_mappingHandle) {
        ::CloseHandle(static_cast<HANDLE>(m_mappingHandle));
        m_mappingHandle = nullptr;
    }
    if (m_fileHandle) {
        ::CloseHandle(static_cast<HANDLE>(m_fileHandle));
        m_fileHandle = nullptr;
    }
}

} // namespace tinyvmm
