/**
 * @file input_queue.h
 * @brief Cache-line-padded, lock-free SPSC ring buffer for batched input,
 *        6DOF pose, and internal chunk recycling.
 *
 * WHY cache-line padding (`alignas(64)`): producer cursors (`tail_`,
 * `head_cache_`, `dropped_`) and consumer cursors (`head_`, `tail_cache_`)
 * live on separate 64-byte cache lines so concurrent producer/consumer
 * threads never cause false-sharing cache-line invalidations.
 *
 * WHY batch push/drain: copying N trivially-copyable events via at most two
 * memcpy calls (handling ring wrap) and publishing ONE release store cuts
 * atomic traffic from O(N) down to O(1) per frame.
 */

#ifndef SKOLLA_ENGINE_CORE_INPUT_QUEUE_H
#define SKOLLA_ENGINE_CORE_INPUT_QUEUE_H

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

#include "skolla_engine/skolla_input_event.h"
#include "skolla_engine/skolla_pose_event.h"

namespace skolla {

template <typename T, uint32_t Capacity>
class SpscQueue {
    static_assert((Capacity >= 2u) && ((Capacity & (Capacity - 1u)) == 0u),
                  "SpscQueue Capacity must be a power of two >= 2");
    static_assert(std::is_trivially_copyable_v<T>,
                  "SpscQueue element type must be trivially copyable for batch memcpy");

public:
    static constexpr uint32_t kCapacity = Capacity;

    /**
     * @brief Attempts to stage a single item (producer thread only).
     */
    bool try_push(const T& item) noexcept {
        const uint32_t tail = tail_.load(std::memory_order_relaxed);
        if (tail - head_cache_ >= kCapacity) {
            head_cache_ = head_.load(std::memory_order_acquire);
            if (tail - head_cache_ >= kCapacity) {
                dropped_.fetch_add(1u, std::memory_order_release);
                return false;
            }
        }
        slots_[tail & kMask] = item;
        tail_.store(tail + 1u, std::memory_order_release);
        return true;
    }

    /**
     * @brief Stages up to `count` items in bulk with a single release store.
     * @return Number of items actually staged; any excess is dropped and
     *         counted in `dropped()`.
     * @note Thread-safety: single producer thread only, concurrent with consumer.
     */
    uint32_t try_push_batch(const T* items, uint32_t count) noexcept {
        if (count == 0u || items == nullptr) {
            return 0u;
        }
        const uint32_t tail = tail_.load(std::memory_order_relaxed);
        uint32_t free_slots = kCapacity - (tail - head_cache_);
        if (free_slots < count) {
            head_cache_ = head_.load(std::memory_order_acquire);
            free_slots = kCapacity - (tail - head_cache_);
        }
        const uint32_t to_push = std::min(count, free_slots);
        if (to_push > 0u) {
            const uint32_t start = tail & kMask;
            const uint32_t first_part = std::min(to_push, kCapacity - start);
            std::memcpy(&slots_[start], items, static_cast<size_t>(first_part) * sizeof(T));
            const uint32_t second_part = to_push - first_part;
            if (second_part > 0u) {
                std::memcpy(&slots_[0], items + first_part,
                            static_cast<size_t>(second_part) * sizeof(T));
            }
            // Release: all copied payloads become visible before the new tail.
            tail_.store(tail + to_push, std::memory_order_release);
        }
        const uint32_t overflow = count - to_push;
        if (overflow > 0u) {
            dropped_.fetch_add(overflow, std::memory_order_release);
        }
        return to_push;
    }

    /**
     * @brief Pops one staged item (consumer thread only).
     */
    bool try_pop(T& out) noexcept {
        const uint32_t head = head_.load(std::memory_order_relaxed);
        if (head == tail_cache_) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            if (head == tail_cache_) {
                return false;
            }
        }
        out = slots_[head & kMask];
        head_.store(head + 1u, std::memory_order_release);
        return true;
    }

    /**
     * @brief Drains all currently staged items into `out` in bulk with a
     *        single release store (consumer thread only).
     * @return Number of items drained.
     */
    uint32_t drain_batch(std::vector<T>& out) {
        out.clear();
        const uint32_t head = head_.load(std::memory_order_relaxed);
        uint32_t available = tail_cache_ - head;
        if (available == 0u) {
            tail_cache_ = tail_.load(std::memory_order_acquire);
            available = tail_cache_ - head;
            if (available == 0u) {
                return 0u;
            }
        } else {
            // Refresh once so a single drain captures everything currently queued.
            tail_cache_ = tail_.load(std::memory_order_acquire);
            available = tail_cache_ - head;
        }
        out.resize(available);
        const uint32_t start = head & kMask;
        const uint32_t first_part = std::min(available, kCapacity - start);
        std::memcpy(out.data(), &slots_[start], static_cast<size_t>(first_part) * sizeof(T));
        const uint32_t second_part = available - first_part;
        if (second_part > 0u) {
            std::memcpy(out.data() + first_part, &slots_[0],
                        static_cast<size_t>(second_part) * sizeof(T));
        }
        head_.store(head + available, std::memory_order_release);
        return available;
    }

    /** @brief Count of items dropped due to a full ring. Acquire: items staged
     *         before an observed drop are visible to a following drain. */
    [[nodiscard]] uint32_t dropped() const noexcept {
        return dropped_.load(std::memory_order_acquire);
    }

private:
    static constexpr uint32_t kMask = kCapacity - 1u;

    // Producer-owned cache line (no false sharing with consumer).
    alignas(64) std::atomic<uint32_t> tail_{0};
    uint32_t head_cache_{0};
    std::atomic<uint32_t> dropped_{0};

    // Consumer-owned cache line.
    alignas(64) std::atomic<uint32_t> head_{0};
    uint32_t tail_cache_{0};

    // Contiguous ring storage on its own cache line.
    alignas(64) T slots_[kCapacity]{};
};

using InputQueue = SpscQueue<SkollaInputEvent, 2048u>;
using PoseQueue  = SpscQueue<SkollaPoseEvent, 512u>;

} // namespace skolla

#endif /* SKOLLA_ENGINE_CORE_INPUT_QUEUE_H */
