#include "platform/windows/FileBlockDevice.h"

#include "platform/Logging.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>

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

    [[nodiscard]] std::uint64_t queryCapacity(HANDLE handle, const std::string& path)
    {
        LARGE_INTEGER size {};
        if (!::GetFileSizeEx(handle, &size))
            throwLastError("cannot query disk image size: " + path);
        return static_cast<std::uint64_t>(size.QuadPart);
    }

    [[nodiscard]] bool transferOne(HANDLE handle, std::uint64_t offset, std::uint8_t* data, std::size_t size, bool writing)
    {
        HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event)
            return false;

        bool success = true;
        std::size_t done = 0;
        while (done < size) {
            const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(
                size - done, std::numeric_limits<DWORD>::max()));
            OVERLAPPED overlapped {};
            const std::uint64_t position = offset + done;
            overlapped.Offset = static_cast<DWORD>(position);
            overlapped.OffsetHigh = static_cast<DWORD>(position >> 32);
            overlapped.hEvent = event;
            if (!::ResetEvent(event)) {
                success = false;
                break;
            }

            DWORD moved = 0;
            const BOOL ok = writing
                ? ::WriteFile(handle, data + done, chunk, &moved, &overlapped)
                : ::ReadFile(handle, data + done, chunk, &moved, &overlapped);
            if (!ok) {
                const DWORD error = ::GetLastError();
                if (error != ERROR_IO_PENDING) {
                    success = false;
                    break;
                }
                if (!::GetOverlappedResult(handle, &overlapped, &moved, TRUE)) {
                    success = false;
                    break;
                }
            }
            if (moved == 0) {
                success = false;
                break;
            }
            done += moved;
        }
        ::CloseHandle(event);
        return success;
    }

    [[nodiscard]] bool transfer(HANDLE handle, std::uint64_t offset, std::span<const BlockSegment> segments, bool writing)
    {
        for (const BlockSegment& segment : segments) {
            if (segment.size == 0)
                continue;
            if (!transferOne(handle, offset, segment.data, segment.size, writing))
                return false;
            offset += segment.size;
        }
        return true;
    }

} // namespace

FileBlockDevice::FileBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize)
    : m_logicalBlockSize(logicalBlockSize ? logicalBlockSize : 512)
    , m_readOnly(readOnly)
{
    const std::string filePath(path);
    const DWORD access = readOnly ? GENERIC_READ : (GENERIC_READ | GENERIC_WRITE);
    HANDLE handle = ::CreateFileW(widenUtf8(path).c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS | FILE_FLAG_OVERLAPPED, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        throwLastError("cannot open disk image: " + filePath);

    m_handle = handle;
    m_capacityBytes = queryCapacity(handle, filePath);
    logInfo("block: {} ({} bytes, {}-byte blocks{})", filePath, m_capacityBytes,
        m_logicalBlockSize, readOnly ? ", read-only" : "");
}

FileBlockDevice::~FileBlockDevice()
{
    if (m_handle)
        ::CloseHandle(static_cast<HANDLE>(m_handle));
}

bool FileBlockDevice::withinCapacity(std::uint64_t offset, std::span<const BlockSegment> segments) const
{
    std::uint64_t total = 0;
    for (const BlockSegment& segment : segments) {
        if (segment.size > std::numeric_limits<std::uint64_t>::max() - total)
            return false;
        total += segment.size;
    }
    return offset <= m_capacityBytes && total <= m_capacityBytes - offset;
}

bool FileBlockDevice::readv(std::uint64_t offset, std::span<const BlockSegment> segments)
{
    if (!withinCapacity(offset, segments))
        return false;
    return transfer(static_cast<HANDLE>(m_handle), offset, segments, false);
}

bool FileBlockDevice::writev(std::uint64_t offset, std::span<const BlockSegment> segments)
{
    if (m_readOnly || !withinCapacity(offset, segments))
        return false;
    return transfer(static_cast<HANDLE>(m_handle), offset, segments, true);
}

bool FileBlockDevice::flush()
{
    if (m_readOnly)
        return true;
    return ::FlushFileBuffers(static_cast<HANDLE>(m_handle)) != 0;
}

} // namespace tinyvmm
