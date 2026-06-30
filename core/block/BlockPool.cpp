#include "core/block/BlockPool.h"

#include <algorithm>
#include <utility>

namespace tinyvmm {

namespace {

    [[nodiscard]] unsigned resolveThreadCount(unsigned requested)
    {
        if (requested != 0)
            return requested;
        const unsigned detected = std::thread::hardware_concurrency();
        return std::clamp<unsigned>(detected, 2, 32);
    }

} // namespace

BlockPool::BlockPool(unsigned threadCount)
{
    const unsigned count = resolveThreadCount(threadCount);
    m_threads.reserve(count);
    for (unsigned i = 0; i < count; ++i)
        m_threads.emplace_back(&BlockPool::worker, this);
}

BlockPool::~BlockPool()
{
    {
        std::lock_guard lock(m_mutex);
        m_stop = true;
    }
    m_workAvailable.notify_all();
    for (std::thread& thread : m_threads) {
        if (thread.joinable())
            thread.join();
    }
}

void BlockPool::submit(BlockOp op)
{
    {
        std::lock_guard lock(m_mutex);
        m_queue.push(std::move(op));
    }
    m_workAvailable.notify_one();
}

void BlockPool::drain()
{
    std::unique_lock lock(m_mutex);
    m_idle.wait(lock, [this] { return m_queue.empty() && m_activeCount == 0; });
}

bool BlockPool::execute(const BlockOp& op)
{
    if (!op.device)
        return false;

    switch (op.type) {
    case BlockOpType::Read:
        return op.device->readv(op.offset, op.segments);
    case BlockOpType::Write:
        return op.device->writev(op.offset, op.segments);
    case BlockOpType::Flush:
        return op.device->flush();
    }
    return false;
}

void BlockPool::worker()
{
    for (;;) {
        BlockOp op;
        {
            std::unique_lock lock(m_mutex);
            m_workAvailable.wait(lock, [this] { return m_stop || !m_queue.empty(); });
            if (m_stop && m_queue.empty())
                return;

            op = std::move(m_queue.front());
            m_queue.pop();
            ++m_activeCount;
        }

        const bool success = execute(op);
        if (op.completion)
            op.completion(success);

        {
            std::lock_guard lock(m_mutex);
            --m_activeCount;
            if (m_queue.empty() && m_activeCount == 0)
                m_idle.notify_all();
        }
    }
}

} // namespace tinyvmm
