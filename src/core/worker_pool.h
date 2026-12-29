/**
 * @file worker_pool.h
 * @brief Small process-wide fork/join pool for data-parallel engine work
 *        (skeletal rig evaluation).
 *
 * WHY not Jolt's job system: it only exists once a scene has physics, and needs
 * Jolt's global allocator registration.
 */

#ifndef SKOLLA_ENGINE_CORE_WORKER_POOL_H
#define SKOLLA_ENGINE_CORE_WORKER_POOL_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace skolla {

class WorkerPool {
public:
    /** @brief Processes item `index`; `thread_index` is in [0, thread_count()). Must not throw. */
    using TaskFn = void (*)(void* context, uint32_t index, uint32_t thread_index);

    /**
     * @brief The shared pool, kept alive while any caller holds the pointer (its
     *        threads are joined when the last owner releases it). Null when the
     *        platform has no threads or only one core.
     */
    [[nodiscard]] static std::shared_ptr<WorkerPool> acquire() noexcept;

    ~WorkerPool();
    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    /** @brief Worker threads plus the calling thread. */
    [[nodiscard]] uint32_t thread_count() const noexcept {
        return static_cast<uint32_t>(threads_.size()) + 1u;
    }

    /**
     * @brief Runs `fn` for every index in [0, count) on the workers and the
     *        calling thread, returning once all are done.
     * @return false (nothing ran) if another engine is using the pool; the
     *         caller then does the work itself instead of waiting.
     * @note Allocation-free.
     */
    bool try_run(uint32_t count, uint32_t grain, TaskFn fn, void* context) noexcept;

private:
    explicit WorkerPool(uint32_t workers);
    void stop_() noexcept;
    void worker_main_(uint32_t thread_index) noexcept;
    void drain_(uint32_t thread_index) noexcept;

    std::mutex              dispatch_mutex_; // one dispatcher at a time
    std::mutex              mutex_;          // guards the fields below
    std::condition_variable work_cv_;
    std::condition_variable done_cv_;
    uint64_t                generation_{0};
    uint32_t                busy_{0};
    bool                    stop_requested_{false};

    TaskFn                fn_{nullptr};
    void*                 context_{nullptr};
    uint32_t              count_{0};
    uint32_t              grain_{1};
    std::atomic<uint32_t> next_{0};

    std::vector<std::thread> threads_;
};

} // namespace skolla

#endif /* SKOLLA_ENGINE_CORE_WORKER_POOL_H */
