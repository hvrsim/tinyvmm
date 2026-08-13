#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include <sys/uio.h>

namespace tinyvmm {

// Small RAII wrapper over raw Linux io_uring syscalls. It owns one ring for one
// thread and optionally registers the target fd once, keeping hot I/O paths to a
// compact SQE plus one enter/wait.
class IoUring final {
public:
    [[nodiscard]] static bool available();

    explicit IoUring(int fd, unsigned entries = 8, bool registerFile = true);
    ~IoUring();

    IoUring(const IoUring&) = delete;
    IoUring& operator=(const IoUring&) = delete;

    [[nodiscard]] int readv(std::uint64_t offset, std::span<const iovec> buffers);
    [[nodiscard]] int writev(std::uint64_t offset, std::span<const iovec> buffers);
    [[nodiscard]] int poll(std::uint32_t events, int timeoutMilliseconds);
    [[nodiscard]] int fsyncData();
    void cancel();

private:
    void cleanup();
    [[nodiscard]] void* byteOffset(void* address, std::uint32_t offset) const;
    [[nodiscard]] void* prepareSqe();
    [[nodiscard]] int submitReadWrite(std::uint8_t opcode, std::uint64_t offset, std::span<const iovec> buffers);
    [[nodiscard]] int submitAndWait();

    int m_ringFd { -1 };
    int m_fd { -1 };
    void* m_sqRing { nullptr };
    void* m_cqRing { nullptr };
    void* m_sqes { nullptr };
    std::size_t m_sqRingSize { 0 };
    std::size_t m_cqRingSize { 0 };
    std::size_t m_sqesSize { 0 };
    bool m_cqRingShared { false };
    bool m_fixedFile { false };
    std::uint32_t* m_sqHead { nullptr };
    std::uint32_t* m_sqTail { nullptr };
    std::uint32_t* m_sqRingMask { nullptr };
    std::uint32_t* m_sqRingEntries { nullptr };
    std::uint32_t* m_sqArray { nullptr };
    std::uint32_t* m_cqHead { nullptr };
    std::uint32_t* m_cqTail { nullptr };
    std::uint32_t* m_cqRingMask { nullptr };
    void* m_cqes { nullptr };
};

} // namespace tinyvmm
