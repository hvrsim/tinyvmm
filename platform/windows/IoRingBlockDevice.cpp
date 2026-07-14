#include "platform/windows/FileBlockDevice.h"

#include "platform/BlockBackend.h"
#include "platform/Logging.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#if __has_include(<sdkddkver.h>) && __has_include(<ioringapi.h>)
#include <sdkddkver.h>
#if defined(NTDDI_WIN10_CO) && NTDDI_VERSION >= NTDDI_WIN10_CO
#include <ioringapi.h>
#define TINYVMM_HAS_IO_RING 1
#if defined(NTDDI_WIN10_NI) && NTDDI_VERSION >= NTDDI_WIN10_NI
#define TINYVMM_HAS_IO_RING_WRITE 1
#endif
#endif
#endif

namespace tinyvmm {

namespace {

#if TINYVMM_HAS_IO_RING

    constexpr std::uint32_t RingEntries = 64;
    constexpr UINT_PTR RegisterUserData = 1;
    constexpr UINT_PTR IoUserData = 2;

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

    [[nodiscard]] bool syncTransferOne(HANDLE handle, std::uint64_t offset, std::uint8_t* data, std::size_t size, bool writing)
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

    [[nodiscard]] bool syncTransfer(HANDLE handle, std::uint64_t offset, std::span<const BlockSegment> segments, bool writing)
    {
        for (const BlockSegment& segment : segments) {
            if (segment.size == 0)
                continue;
            if (!syncTransferOne(handle, offset, segment.data, segment.size, writing))
                return false;
            offset += segment.size;
        }
        return true;
    }

    using QueryIoRingCapabilitiesFunction = HRESULT(WINAPI*)(IORING_CAPABILITIES*);
    using IsIoRingOpSupportedFunction = BOOL(WINAPI*)(HIORING, IORING_OP_CODE);
    using CreateIoRingFunction = HRESULT(WINAPI*)(IORING_VERSION, IORING_CREATE_FLAGS, UINT32, UINT32, HIORING*);
    using CloseIoRingFunction = HRESULT(WINAPI*)(HIORING);
    using SubmitIoRingFunction = HRESULT(WINAPI*)(HIORING, UINT32, UINT32, UINT32*);
    using PopIoRingCompletionFunction = HRESULT(WINAPI*)(HIORING, IORING_CQE*);
    using BuildIoRingReadFileFunction = HRESULT(WINAPI*)(HIORING, IORING_HANDLE_REF, IORING_BUFFER_REF, UINT32, UINT64, UINT_PTR, IORING_SQE_FLAGS);
    using BuildIoRingRegisterFileHandlesFunction = HRESULT(WINAPI*)(HIORING, UINT32, HANDLE const[], UINT_PTR);
#if TINYVMM_HAS_IO_RING_WRITE
    using BuildIoRingWriteFileFunction = HRESULT(WINAPI*)(HIORING, IORING_HANDLE_REF, IORING_BUFFER_REF, UINT32, UINT64, FILE_WRITE_FLAGS, UINT_PTR, IORING_SQE_FLAGS);
    using BuildIoRingFlushFileFunction = HRESULT(WINAPI*)(HIORING, IORING_HANDLE_REF, FILE_FLUSH_MODE, UINT_PTR, IORING_SQE_FLAGS);
#endif

    struct IoRingApi {
        QueryIoRingCapabilitiesFunction queryCapabilities { nullptr };
        IsIoRingOpSupportedFunction isOpSupported { nullptr };
        CreateIoRingFunction create { nullptr };
        CloseIoRingFunction close { nullptr };
        SubmitIoRingFunction submit { nullptr };
        PopIoRingCompletionFunction pop { nullptr };
        BuildIoRingReadFileFunction buildRead { nullptr };
        BuildIoRingRegisterFileHandlesFunction buildRegisterHandles { nullptr };
#if TINYVMM_HAS_IO_RING_WRITE
        BuildIoRingWriteFileFunction buildWrite { nullptr };
        BuildIoRingFlushFileFunction buildFlush { nullptr };
#endif
    };

    template <typename Function>
    [[nodiscard]] Function loadKernel32(HMODULE module, const char* name)
    {
        return reinterpret_cast<Function>(::GetProcAddress(module, name));
    }

    [[nodiscard]] std::optional<IoRingApi> loadIoRingApi()
    {
        HMODULE kernel32 = ::GetModuleHandleW(L"kernel32.dll");
        if (!kernel32)
            return std::nullopt;

        IoRingApi api {
            .queryCapabilities = loadKernel32<QueryIoRingCapabilitiesFunction>(kernel32, "QueryIoRingCapabilities"),
            .isOpSupported = loadKernel32<IsIoRingOpSupportedFunction>(kernel32, "IsIoRingOpSupported"),
            .create = loadKernel32<CreateIoRingFunction>(kernel32, "CreateIoRing"),
            .close = loadKernel32<CloseIoRingFunction>(kernel32, "CloseIoRing"),
            .submit = loadKernel32<SubmitIoRingFunction>(kernel32, "SubmitIoRing"),
            .pop = loadKernel32<PopIoRingCompletionFunction>(kernel32, "PopIoRingCompletion"),
            .buildRead = loadKernel32<BuildIoRingReadFileFunction>(kernel32, "BuildIoRingReadFile"),
            .buildRegisterHandles = loadKernel32<BuildIoRingRegisterFileHandlesFunction>(kernel32, "BuildIoRingRegisterFileHandles"),
#if TINYVMM_HAS_IO_RING_WRITE
            .buildWrite = loadKernel32<BuildIoRingWriteFileFunction>(kernel32, "BuildIoRingWriteFile"),
            .buildFlush = loadKernel32<BuildIoRingFlushFileFunction>(kernel32, "BuildIoRingFlushFile"),
#endif
        };

        if (!api.queryCapabilities || !api.isOpSupported || !api.create || !api.close || !api.submit
            || !api.pop || !api.buildRead || !api.buildRegisterHandles)
            return std::nullopt;
        return api;
    }

    [[nodiscard]] const IoRingApi* ioRingApi()
    {
        static const std::optional<IoRingApi> api = loadIoRingApi();
        return api ? &*api : nullptr;
    }

    class IoRingThreadRing {
    public:
        IoRingThreadRing(const IoRingApi& api, HANDLE handle)
            : m_api(api)
            , m_handle(handle)
        {
            try {
                IORING_CAPABILITIES capabilities {};
                if (FAILED(m_api.queryCapabilities(&capabilities)) || capabilities.MaxVersion < IORING_VERSION_1)
                    throw std::runtime_error("IO Ring is unavailable");

                const IORING_CREATE_FLAGS flags {
                    .Required = IORING_CREATE_REQUIRED_FLAGS_NONE,
                    .Advisory = IORING_CREATE_ADVISORY_FLAGS_NONE,
                };
                if (FAILED(m_api.create(IORING_VERSION_1, flags, RingEntries, RingEntries * 2, &m_ring)))
                    throw std::runtime_error("CreateIoRing failed");
                if (!m_api.isOpSupported(m_ring, IORING_OP_READ))
                    throw std::runtime_error("IO Ring read is unsupported");

                HANDLE handles[] { handle };
                const std::optional<IORING_CQE> cqe = SUCCEEDED(m_api.buildRegisterHandles(m_ring, 1, handles, RegisterUserData))
                    ? submitAndPop(1)
                    : std::nullopt;
                m_registeredHandle = cqe && cqe->ResultCode == S_OK;
            } catch (...) {
                if (m_ring)
                    m_api.close(m_ring);
                throw;
            }
        }

        ~IoRingThreadRing()
        {
            if (m_ring)
                m_api.close(m_ring);
        }

        IoRingThreadRing(const IoRingThreadRing&) = delete;
        IoRingThreadRing& operator=(const IoRingThreadRing&) = delete;

        [[nodiscard]] bool read(std::uint64_t offset, std::uint8_t* data, std::size_t size)
        {
            return transfer(offset, data, size, false);
        }

#if TINYVMM_HAS_IO_RING_WRITE
        [[nodiscard]] bool canWrite() const { return m_api.buildWrite && m_api.isOpSupported(m_ring, IORING_OP_WRITE); }
        [[nodiscard]] bool canFlush() const { return m_api.buildFlush && m_api.isOpSupported(m_ring, IORING_OP_FLUSH); }

        [[nodiscard]] bool write(std::uint64_t offset, std::uint8_t* data, std::size_t size)
        {
            return transfer(offset, data, size, true);
        }

        [[nodiscard]] bool flush()
        {
            if (!canFlush())
                return false;
            if (FAILED(m_api.buildFlush(m_ring, fileRef(), static_cast<FILE_FLUSH_MODE>(0), IoUserData, IOSQE_FLAGS_NONE)))
                return false;
            const std::optional<IORING_CQE> cqe = submitAndPop(1);
            return cqe && cqe->ResultCode == S_OK;
        }
#else
        [[nodiscard]] bool canWrite() const { return false; }
        [[nodiscard]] bool canFlush() const { return false; }
        [[nodiscard]] bool write(std::uint64_t, std::uint8_t*, std::size_t) { return false; }
        [[nodiscard]] bool flush() { return false; }
#endif

    private:
        [[nodiscard]] IORING_HANDLE_REF fileRef() const
        {
            return m_registeredHandle ? IoRingHandleRefFromIndex(0) : IoRingHandleRefFromHandle(m_handle);
        }

        [[nodiscard]] std::optional<IORING_CQE> submitAndPop(UINT32 waitOperations)
        {
            UINT32 submitted = 0;
            if (FAILED(m_api.submit(m_ring, waitOperations, INFINITE, &submitted)))
                return std::nullopt;

            IORING_CQE cqe {};
            while (m_api.pop(m_ring, &cqe) == S_FALSE) {
                if (FAILED(m_api.submit(m_ring, 1, INFINITE, nullptr)))
                    return std::nullopt;
            }
            return cqe;
        }

        [[nodiscard]] bool transfer(std::uint64_t offset, std::uint8_t* data, std::size_t size, bool writing)
        {
            std::size_t done = 0;
            while (done < size) {
                const auto chunk = static_cast<UINT32>(std::min<std::size_t>(
                    size - done, std::numeric_limits<UINT32>::max()));
                const IORING_BUFFER_REF buffer = IoRingBufferRefFromPointer(data + done);

#if TINYVMM_HAS_IO_RING_WRITE
                const HRESULT built = writing
                    ? m_api.buildWrite(m_ring, fileRef(), buffer, chunk, offset + done, static_cast<FILE_WRITE_FLAGS>(0), IoUserData, IOSQE_FLAGS_NONE)
                    : m_api.buildRead(m_ring, fileRef(), buffer, chunk, offset + done, IoUserData, IOSQE_FLAGS_NONE);
#else
                if (writing)
                    return false;
                const HRESULT built = m_api.buildRead(m_ring, fileRef(), buffer, chunk, offset + done, IoUserData, IOSQE_FLAGS_NONE);
#endif
                if (FAILED(built))
                    return false;

                const std::optional<IORING_CQE> cqe = submitAndPop(1);
                if (!cqe || cqe->ResultCode != S_OK || cqe->Information == 0)
                    return false;
                done += static_cast<std::size_t>(cqe->Information);
            }
            return true;
        }

        const IoRingApi& m_api;
        HIORING m_ring { nullptr };
        HANDLE m_handle { nullptr };
        bool m_registeredHandle { false };
    };

    class IoRingBlockDevice final : public BlockDevice {
    public:
        [[nodiscard]] static std::unique_ptr<BlockDevice> create(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize)
        {
            if (!ioRingApi())
                return nullptr;
            auto device = std::make_unique<IoRingBlockDevice>(path, readOnly, logicalBlockSize);
            try {
                static_cast<void>(device->ringForThread());
            } catch (const std::runtime_error&) {
                return nullptr;
            }
            return device;
        }

        IoRingBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize)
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
            logInfo("block: {} ({} bytes, {}-byte blocks{}, IO Ring)", filePath, m_capacityBytes,
                m_logicalBlockSize, readOnly ? ", read-only" : "");
        }

        ~IoRingBlockDevice() override
        {
            {
                std::lock_guard lock(m_ringMutex);
                m_rings.clear();
            }
            if (m_handle)
                ::CloseHandle(m_handle);
        }

        IoRingBlockDevice(const IoRingBlockDevice&) = delete;
        IoRingBlockDevice& operator=(const IoRingBlockDevice&) = delete;

        [[nodiscard]] std::uint64_t capacityBytes() const override { return m_capacityBytes; }
        [[nodiscard]] std::uint32_t logicalBlockSize() const override { return m_logicalBlockSize; }
        [[nodiscard]] bool readOnly() const override { return m_readOnly; }

        [[nodiscard]] bool readv(std::uint64_t offset, std::span<const BlockSegment> segments) override
        {
            if (!withinCapacity(offset, segments))
                return false;
            std::shared_ptr<IoRingThreadRing> ring;
            try {
                ring = ringForThread();
            } catch (const std::runtime_error&) {
                return false;
            }
            for (const BlockSegment& segment : segments) {
                if (segment.size != 0 && !ring->read(offset, segment.data, segment.size))
                    return false;
                offset += segment.size;
            }
            return true;
        }

        [[nodiscard]] bool writev(std::uint64_t offset, std::span<const BlockSegment> segments) override
        {
            if (m_readOnly || !withinCapacity(offset, segments))
                return false;
            std::shared_ptr<IoRingThreadRing> ring;
            try {
                ring = ringForThread();
            } catch (const std::runtime_error&) {
                return false;
            }
            if (ring->canWrite()) {
                for (const BlockSegment& segment : segments) {
                    if (segment.size != 0 && !ring->write(offset, segment.data, segment.size))
                        return false;
                    offset += segment.size;
                }
                return true;
            }
            return syncTransfer(static_cast<HANDLE>(m_handle), offset, segments, true);
        }

        [[nodiscard]] bool flush() override
        {
            if (m_readOnly)
                return true;
            std::shared_ptr<IoRingThreadRing> ring;
            try {
                ring = ringForThread();
            } catch (const std::runtime_error&) {
                return false;
            }
            if (ring->canFlush())
                return ring->flush();
            return ::FlushFileBuffers(static_cast<HANDLE>(m_handle)) != 0;
        }

    private:
        [[nodiscard]] bool withinCapacity(std::uint64_t offset, std::span<const BlockSegment> segments) const
        {
            std::uint64_t total = 0;
            for (const BlockSegment& segment : segments) {
                if (segment.size > std::numeric_limits<std::uint64_t>::max() - total)
                    return false;
                total += segment.size;
            }
            return offset <= m_capacityBytes && total <= m_capacityBytes - offset;
        }

        [[nodiscard]] std::shared_ptr<IoRingThreadRing> ringForThread()
        {
            static thread_local std::unordered_map<const IoRingBlockDevice*, std::weak_ptr<IoRingThreadRing>> rings;

            auto& weakRing = rings[this];
            if (auto ring = weakRing.lock())
                return ring;

            auto ring = std::make_shared<IoRingThreadRing>(*ioRingApi(), static_cast<HANDLE>(m_handle));
            {
                std::lock_guard lock(m_ringMutex);
                m_rings.push_back(ring);
            }
            weakRing = ring;
            return ring;
        }

        void* m_handle { nullptr };
        std::uint64_t m_capacityBytes { 0 };
        std::uint32_t m_logicalBlockSize { 512 };
        bool m_readOnly { false };
        std::mutex m_ringMutex;
        std::vector<std::shared_ptr<IoRingThreadRing>> m_rings;
    };

#endif

} // namespace

std::unique_ptr<BlockDevice> createBlockDevice(std::string_view path, bool readOnly, std::uint32_t logicalBlockSize)
{
#if TINYVMM_HAS_IO_RING
    if (auto device = IoRingBlockDevice::create(path, readOnly, logicalBlockSize)) {
        static std::once_flag logOnce;
        std::call_once(logOnce, [] { logInfo("platform/windows: accelerator io_ring=enabled"); });
        return device;
    }
    logInfo("block: IO Ring unavailable; using overlapped file I/O");
#endif
    return std::make_unique<FileBlockDevice>(path, readOnly, logicalBlockSize);
}

} // namespace tinyvmm
