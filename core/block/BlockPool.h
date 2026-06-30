#pragma once

#include "core/block/BlockDevice.h"

#include <cstdint>
#include <functional>
#include <queue>
#include <vector>

#include <condition_variable>
#include <mutex>
#include <thread>

namespace tinyvmm {

enum class BlockOpType {
    Read,
    Write,
    Flush,
};

// One unit of work for the BlockPool: an operation against a device over a set
// of guest-memory segments, plus a completion invoked (on a pool thread) with
// the success flag once the I/O finishes.
struct BlockOp {
    BlockDevice* device { nullptr };
    BlockOpType type { BlockOpType::Read };
    std::uint64_t offset { 0 };
    std::vector<BlockSegment> segments;
    std::function<void(bool success)> completion;
};

// A fixed pool of worker threads that run BlockOps asynchronously. Submitting an
// operation never blocks on the disk, so a device's request queue can keep many
// I/Os in flight across all cores at once; completions run on the worker that
// served them.
class BlockPool {
public:
    explicit BlockPool(unsigned threadCount = 0);
    ~BlockPool();

    BlockPool(const BlockPool&) = delete;
    BlockPool& operator=(const BlockPool&) = delete;

    void submit(BlockOp op);

    // Blocks until every queued and in-flight operation (and its completion) has
    // finished. Used at shutdown so no completion outlives the devices it
    // references.
    void drain();

    [[nodiscard]] std::size_t threadCount() const { return m_threads.size(); }

private:
    void worker();
    [[nodiscard]] static bool execute(const BlockOp& op);

    std::vector<std::thread> m_threads;
    std::queue<BlockOp> m_queue;
    mutable std::mutex m_mutex;
    std::condition_variable m_workAvailable;
    std::condition_variable m_idle;
    std::size_t m_activeCount { 0 };
    bool m_stop { false };
};

} // namespace tinyvmm
