/**
 * @file input_queue.h
 * @brief Lock-free SPSC ring buffer staging raw MetaInputEvent batches.
 *
 * WHY lock-free: meta_engine_push_input() is called from the host's
 * input/render thread while meta_engine_step() drains on the simulation
 * thread. A mutex here would put a lock on the host's hottest thread, which
 * the architecture explicitly forbids (plan rule 4.2: zero mutex stalls).
 * Single-producer/single-consumer is the declared threading model of the
 * C-ABI (documented on meta_engine_push_input), so the classic head/tail
 * ring with acquire/release ordering is correct without CAS loops.
 *
 * Events that do not fit (host flooding faster than the sim consumes) are
 * dropped and counted - never blocked, never silent: the dropped counter is
 * surfaced through MetaEngine::stats() so hosts/debug builds can detect it.
 */

#ifndef META_ENGINE_CORE_INPUT_QUEUE_H
#define META_ENGINE_CORE_INPUT_QUEUE_H

#include <atomic>
#include <cstdint>

#include "meta_engine/meta_input_event.h"

namespace meta {

class InputQueue {
public:
    /**
     * @brief Attempts to stage one event.
     * @return true if stored; false if the ring was full (event dropped and
     *         the dropped counter incremented).
     * @note Thread-safety: producer thread only. Safe concurrently with
     *       try_pop() on the consumer thread.
     */
    bool try_push(const MetaInputEvent& event) {
        // Capacity is a power of two so the wrap test is a mask, not a
        // division - keeps the hot path branch-predictable.
        const uint32_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cache_ >= kCapacity) {
            // Refresh the consumer cursor; the previous read may be stale.
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ >= kCapacity) {
                dropped_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        slots_[tail & kMask] = event;
        // Release: the event payload must be visible before the consumer
        // sees the new tail.
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    /**
     * @brief Pops one staged event.
     * @return true and fills `out`; false when the queue is empty.
     * @note Thread-safety: consumer (simulation) thread only.
     */
    bool try_pop(MetaInputEvent& out) {
        const uint32_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) {
                return false;
            }
        }
        out = slots_[head & kMask];
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    /** @brief Number of events dropped due to a full ring. Never resets. */
    [[nodiscard]] uint32_t dropped() const {
        return dropped_.load(std::memory_order_relaxed);
    }

private:
    static constexpr uint32_t kCapacity = 256; // must be a power of two
    static constexpr uint32_t kMask = kCapacity - 1;

    MetaInputEvent slots_[kCapacity]{};
    // Free-running 32-bit counters; wrap-around at 2^32 is harmless because
    // all comparisons use subtraction, not equality.
    std::atomic<uint32_t> head_{0};   // written only by the consumer
    std::atomic<uint32_t> tail_{0};   // written only by the producer
    std::atomic<uint32_t> dropped_{0};
    // Thread-local caches of the other side's counter: reading the shared
    // atomic only when the local view looks full/empty cuts cache-line
    // ping-pong on every push/pop to roughly once per ring fill.
    uint32_t head_cache_{0};          // producer's cached view of head_
    uint32_t tail_cache_{0};          // consumer's cached view of tail_
};

} // namespace meta

#endif /* META_ENGINE_CORE_INPUT_QUEUE_H */
