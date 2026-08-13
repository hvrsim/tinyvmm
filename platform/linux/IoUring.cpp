#include "platform/linux/IoUring.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <stdexcept>

#include <cerrno>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <linux/io_uring.h>

namespace tinyvmm {

namespace {

    [[nodiscard]] int ioUringSetup(unsigned entries, io_uring_params& params)
    {
        return static_cast<int>(::syscall(SYS_io_uring_setup, entries, &params));
    }

    [[nodiscard]] int ioUringEnter(int ringFd, unsigned toSubmit, unsigned minComplete)
    {
        for (;;) {
            const int result = static_cast<int>(::syscall(SYS_io_uring_enter, ringFd, toSubmit, minComplete,
                minComplete ? IORING_ENTER_GETEVENTS : 0, nullptr, 0));
            if (result >= 0 || errno != EINTR)
                return result;
        }
    }

    [[nodiscard]] int ioUringRegister(int ringFd, unsigned opcode, const void* arg, unsigned count)
    {
        return static_cast<int>(::syscall(SYS_io_uring_register, ringFd, opcode, arg, count));
    }

} // namespace

bool IoUring::available()
{
    try {
        IoUring ring(-1, 8, false);
        return true;
    } catch (const std::runtime_error&) {
        return false;
    }
}

IoUring::IoUring(int fd, unsigned entries, bool registerFile)
    : m_fd(fd)
{
    io_uring_params params {};
    try {
        m_ringFd = ioUringSetup(entries ? entries : 8, params);
        if (m_ringFd < 0)
            throw std::runtime_error("io_uring_setup failed");

        const std::size_t sqRingSize = params.sq_off.array + params.sq_entries * sizeof(std::uint32_t);
        const std::size_t cqRingSize = params.cq_off.cqes + params.cq_entries * sizeof(io_uring_cqe);
        m_cqRingShared = (params.features & IORING_FEAT_SINGLE_MMAP) != 0;
        m_sqRingSize = m_cqRingShared ? std::max(sqRingSize, cqRingSize) : sqRingSize;
        m_cqRingSize = cqRingSize;

        m_sqRing = ::mmap(nullptr, m_sqRingSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, m_ringFd, IORING_OFF_SQ_RING);
        if (m_sqRing == MAP_FAILED)
            throw std::runtime_error("cannot mmap io_uring submission ring");

        if (m_cqRingShared) {
            m_cqRing = m_sqRing;
        } else {
            m_cqRing = ::mmap(nullptr, m_cqRingSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, m_ringFd, IORING_OFF_CQ_RING);
            if (m_cqRing == MAP_FAILED)
                throw std::runtime_error("cannot mmap io_uring completion ring");
        }

        m_sqesSize = params.sq_entries * sizeof(io_uring_sqe);
        m_sqes = ::mmap(nullptr, m_sqesSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, m_ringFd, IORING_OFF_SQES);
        if (m_sqes == MAP_FAILED)
            throw std::runtime_error("cannot mmap io_uring SQEs");

        m_sqHead = static_cast<std::uint32_t*>(byteOffset(m_sqRing, params.sq_off.head));
        m_sqTail = static_cast<std::uint32_t*>(byteOffset(m_sqRing, params.sq_off.tail));
        m_sqRingMask = static_cast<std::uint32_t*>(byteOffset(m_sqRing, params.sq_off.ring_mask));
        m_sqRingEntries = static_cast<std::uint32_t*>(byteOffset(m_sqRing, params.sq_off.ring_entries));
        m_sqArray = static_cast<std::uint32_t*>(byteOffset(m_sqRing, params.sq_off.array));

        m_cqHead = static_cast<std::uint32_t*>(byteOffset(m_cqRing, params.cq_off.head));
        m_cqTail = static_cast<std::uint32_t*>(byteOffset(m_cqRing, params.cq_off.tail));
        m_cqRingMask = static_cast<std::uint32_t*>(byteOffset(m_cqRing, params.cq_off.ring_mask));
        m_cqes = byteOffset(m_cqRing, params.cq_off.cqes);

        if (registerFile && fd >= 0) {
            const int registeredFd = fd;
            m_fixedFile = ioUringRegister(m_ringFd, IORING_REGISTER_FILES, &registeredFd, 1) == 0;
        }
        m_fd = m_fixedFile ? 0 : fd;
    } catch (...) {
        cleanup();
        throw;
    }
}

IoUring::~IoUring()
{
    cleanup();
}

int IoUring::readv(std::uint64_t offset, std::span<const iovec> buffers)
{
    return submitReadWrite(IORING_OP_READV, offset, buffers);
}

int IoUring::writev(std::uint64_t offset, std::span<const iovec> buffers)
{
    return submitReadWrite(IORING_OP_WRITEV, offset, buffers);
}

int IoUring::poll(std::uint32_t events, int timeoutMilliseconds)
{
    io_uring_sqe* pollSqe = static_cast<io_uring_sqe*>(prepareSqe());
    io_uring_sqe* timeoutSqe = static_cast<io_uring_sqe*>(prepareSqe());
    if (!pollSqe || !timeoutSqe)
        return -EBUSY;

    __kernel_timespec timeout {
        .tv_sec = timeoutMilliseconds / 1000,
        .tv_nsec = static_cast<long long>(timeoutMilliseconds % 1000) * 1'000'000,
    };

    pollSqe->opcode = IORING_OP_POLL_ADD;
    pollSqe->flags = static_cast<std::uint8_t>((m_fixedFile ? IOSQE_FIXED_FILE : 0) | IOSQE_IO_LINK);
    pollSqe->fd = m_fd;
    pollSqe->poll_events = static_cast<std::uint16_t>(events);
    pollSqe->user_data = 1;

    timeoutSqe->opcode = IORING_OP_LINK_TIMEOUT;
    timeoutSqe->addr = reinterpret_cast<std::uintptr_t>(&timeout);
    timeoutSqe->len = 1;
    timeoutSqe->user_data = 2;

    if (ioUringEnter(m_ringFd, 2, 1) < 0)
        return -errno;

    int pollResult = -ECANCELED;
    unsigned completed = 0;
    while (completed < 2) {
        const std::uint32_t head = std::atomic_ref(*m_cqHead).load(std::memory_order_acquire);
        const std::uint32_t tail = std::atomic_ref(*m_cqTail).load(std::memory_order_acquire);
        if (head == tail) {
            if (ioUringEnter(m_ringFd, 0, 1) < 0)
                return -errno;
            continue;
        }

        const auto* cqes = static_cast<const io_uring_cqe*>(m_cqes);
        const io_uring_cqe& cqe = cqes[head & *m_cqRingMask];
        if (cqe.user_data == 1)
            pollResult = cqe.res;
        std::atomic_ref(*m_cqHead).store(head + 1, std::memory_order_release);
        ++completed;
    }
    return pollResult == -ECANCELED ? 0 : pollResult;
}

int IoUring::fsyncData()
{
    io_uring_sqe* sqe = static_cast<io_uring_sqe*>(prepareSqe());
    if (!sqe)
        return -EBUSY;
    sqe->opcode = IORING_OP_FSYNC;
    sqe->flags = m_fixedFile ? IOSQE_FIXED_FILE : 0;
    sqe->fd = m_fd;
    sqe->fsync_flags = IORING_FSYNC_DATASYNC;
    sqe->user_data = 1;
    return submitAndWait();
}

void IoUring::cancel()
{
    if (m_ringFd < 0 || m_fd < 0)
        return;

    io_uring_sync_cancel_reg cancel {};
    cancel.fd = m_fd;
    cancel.flags = IORING_ASYNC_CANCEL_FD | (m_fixedFile ? IORING_ASYNC_CANCEL_FD_FIXED : 0u);
    cancel.timeout.tv_nsec = 1'000'000;
    static_cast<void>(ioUringRegister(m_ringFd, IORING_REGISTER_SYNC_CANCEL, &cancel, 1));
}

void IoUring::cleanup()
{
    if (m_fixedFile && m_ringFd >= 0)
        (void)ioUringRegister(m_ringFd, IORING_UNREGISTER_FILES, nullptr, 0);
    if (m_sqes && m_sqes != MAP_FAILED)
        ::munmap(m_sqes, m_sqesSize);
    if (m_cqRing && m_cqRing != MAP_FAILED && !m_cqRingShared)
        ::munmap(m_cqRing, m_cqRingSize);
    if (m_sqRing && m_sqRing != MAP_FAILED)
        ::munmap(m_sqRing, m_sqRingSize);
    if (m_ringFd >= 0)
        ::close(m_ringFd);

    m_fixedFile = false;
    m_sqes = nullptr;
    m_cqRing = nullptr;
    m_sqRing = nullptr;
    m_ringFd = -1;
}

void* IoUring::byteOffset(void* address, std::uint32_t offset) const
{
    return static_cast<std::uint8_t*>(address) + offset;
}

void* IoUring::prepareSqe()
{
    const std::uint32_t head = std::atomic_ref(*m_sqHead).load(std::memory_order_acquire);
    const std::uint32_t tail = std::atomic_ref(*m_sqTail).load(std::memory_order_relaxed);
    if (tail - head >= *m_sqRingEntries)
        return nullptr;

    const std::uint32_t index = tail & *m_sqRingMask;
    io_uring_sqe* sqe = &static_cast<io_uring_sqe*>(m_sqes)[index];
    std::memset(sqe, 0, sizeof(*sqe));
    m_sqArray[index] = index;
    std::atomic_ref(*m_sqTail).store(tail + 1, std::memory_order_release);
    return sqe;
}

int IoUring::submitReadWrite(std::uint8_t opcode, std::uint64_t offset, std::span<const iovec> buffers)
{
    if (buffers.empty())
        return 0;

    io_uring_sqe* sqe = static_cast<io_uring_sqe*>(prepareSqe());
    if (!sqe)
        return -EBUSY;
    sqe->opcode = opcode;
    sqe->flags = m_fixedFile ? IOSQE_FIXED_FILE : 0;
    sqe->fd = m_fd;
    sqe->off = offset;
    sqe->addr = reinterpret_cast<std::uintptr_t>(buffers.data());
    sqe->len = static_cast<std::uint32_t>(buffers.size());
    sqe->user_data = 1;
    return submitAndWait();
}

int IoUring::submitAndWait()
{
    if (ioUringEnter(m_ringFd, 1, 1) < 0)
        return -errno;

    for (;;) {
        const std::uint32_t head = std::atomic_ref(*m_cqHead).load(std::memory_order_acquire);
        const std::uint32_t tail = std::atomic_ref(*m_cqTail).load(std::memory_order_acquire);
        if (head != tail) {
            const auto* cqes = static_cast<const io_uring_cqe*>(m_cqes);
            const int result = cqes[head & *m_cqRingMask].res;
            std::atomic_ref(*m_cqHead).store(head + 1, std::memory_order_release);
            return result;
        }
        if (ioUringEnter(m_ringFd, 0, 1) < 0)
            return -errno;
    }
}

} // namespace tinyvmm
