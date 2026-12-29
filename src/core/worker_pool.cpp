/**
 * @file worker_pool.cpp
 * @brief Fork/join pool implementation.
 */

#include "core/worker_pool.h"

#include <algorithm>

#include "core/simulation_worker.h" // SKOLLA_HAS_THREADS

namespace skolla {

std::shared_ptr<WorkerPool> WorkerPool::acquire() noexcept {
#if SKOLLA_HAS_THREADS
    static std::mutex instance_mutex;
    static std::weak_ptr<WorkerPool> instance;
    constexpr uint32_t kMaxWorkers = 3u;

    const std::lock_guard<std::mutex> lock(instance_mutex);
    if (auto pool = instance.lock()) {
        return pool;
    }
    const uint32_t hw = std::thread::hardware_concurrency();
    if (hw < 2u) {
        return nullptr;
    }
    try {
        std::shared_ptr<WorkerPool> pool(new WorkerPool(std::min(hw - 1u, kMaxWorkers)));
        instance = pool;
        return pool;
    } catch (...) {
        return nullptr; // no threads available: callers run serially
    }
#else
    return nullptr;
#endif
}

WorkerPool::WorkerPool(uint32_t workers) {
    threads_.reserve(workers);
    try {
        for (uint32_t i = 0; i < workers; ++i) {
            threads_.emplace_back([this, i] { worker_main_(i + 1u); });
        }
    } catch (...) {
        stop_(); // join the threads that did start
        throw;
    }
}

WorkerPool::~WorkerPool() {
    stop_();
}

void WorkerPool::stop_() noexcept {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stop_requested_ = true;
    }
    work_cv_.notify_all();
    for (std::thread& t : threads_) {
        if (t.joinable()) {
            t.join();
        }
    }
}

bool WorkerPool::try_run(uint32_t count, uint32_t grain, TaskFn fn, void* context) noexcept {
    const std::unique_lock<std::mutex> dispatch(dispatch_mutex_, std::try_to_lock);
    if (!dispatch.owns_lock()) {
        return false;
    }
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        fn_ = fn;
        context_ = context;
        count_ = count;
        grain_ = std::max(1u, grain);
        next_.store(0u, std::memory_order_relaxed);
        busy_ = static_cast<uint32_t>(threads_.size());
        ++generation_;
    }
    work_cv_.notify_all();
    drain_(0u);

    // `context` must outlive every worker's use of it.
    std::unique_lock<std::mutex> lock(mutex_);
    done_cv_.wait(lock, [this] { return busy_ == 0u; });
    return true;
}

void WorkerPool::drain_(uint32_t thread_index) noexcept {
    for (;;) {
        const uint32_t begin = next_.fetch_add(grain_, std::memory_order_relaxed);
        if (begin >= count_) {
            return;
        }
        const uint32_t end = std::min(count_, begin + grain_);
        for (uint32_t i = begin; i < end; ++i) {
            fn_(context_, i, thread_index);
        }
    }
}

void WorkerPool::worker_main_(uint32_t thread_index) noexcept {
    uint64_t seen = 0u;
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        work_cv_.wait(lock, [this, seen] { return stop_requested_ || generation_ != seen; });
        if (stop_requested_) {
            return;
        }
        seen = generation_;
        lock.unlock();
        drain_(thread_index);
        lock.lock();
        if (--busy_ == 0u) {
            done_cv_.notify_one();
        }
    }
}

} // namespace skolla
