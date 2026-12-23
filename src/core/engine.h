/**
 * @file engine.h
 * @brief MetaEngine: headless simulation core owning the ECS world, input &
 *        pose staging queues, hierarchy propagation, batched render flattening,
 *        and triple-buffered snapshot publishing.
 *
 * Threading model:
 *  - push_input() / push_poses(): lock-free single-producer batch staging,
 *    safe concurrently with step() and swap_and_poll().
 *  - step(): simulation thread only; safe concurrently with push_* and
 *    swap_and_poll().
 *  - swap_and_poll(): host render/frame-boundary thread only; wait-free and
 *    safe concurrently with step() and push_*.
 */

#ifndef META_ENGINE_CORE_ENGINE_H
#define META_ENGINE_CORE_ENGINE_H

#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <entt/entt.hpp>

#include "core/demo_systems.h"
#include "core/input_queue.h"
#include "core/log.h"
#include "core/snapshot_manager.h"
#include "ecs/components.h"
#include "meta_engine/meta_engine_c_api.h"

namespace meta {

/** @brief Thread-safe snapshot copy of engine diagnostic counters. */
struct EngineStatsSnapshot {
    uint32_t steps = 0;
    uint32_t frames_published = 0;
    uint32_t inputs_received = 0;
    uint32_t inputs_dropped = 0;
    uint32_t inputs_processed = 0;
    uint32_t poses_received = 0;
    uint32_t poses_dropped = 0;
    uint32_t poses_processed = 0;
    uint32_t entities_created = 0;
    uint32_t entities_destroyed = 0;
    uint32_t commands_emitted = 0;
    float    last_delta_time = 0.0f;
};

class MetaEngine {
public:
    /**
     * @brief Constructs the engine from a validated MetaEngineConfig.
     * @note Thread-safety: main thread only.
     */
    explicit MetaEngine(const MetaEngineConfig& config);

    ~MetaEngine() = default;
    MetaEngine(const MetaEngine&) = delete;
    MetaEngine& operator=(const MetaEngine&) = delete;

    /** @brief Stages a batch of MetaInputEvent records into the lock-free ring. */
    MetaResult push_input(const MetaInputEvent* events, uint32_t count) noexcept;

    /** @brief Stages a batch of 6DOF MetaPoseEvent records into the lock-free ring. */
    MetaResult push_poses(const MetaPoseEvent* poses, uint32_t count) noexcept;

    /** @brief Advances simulation by one tick and commits to the triple buffer. */
    MetaResult step(float delta_time);

    /** @brief Acquires the latest snapshot and drains durable commands. */
    MetaResult swap_and_poll(MetaFrameSnapshot* out);

    // ---- Internal C++ authoring / scene-loader API (never exposed via C-ABI) ----

    /** @brief Creates a renderable root entity with Local/WorldTransform and RootTag. */
    entt::entity create_entity(const math::TRS& local_trs, uint32_t asset_id,
                               uint32_t flags = render_flags::kVisible | render_flags::kCastShadows);

    /** @brief Re-parents `child` under `parent` (returns false on invalid/cycle). */
    bool attach(entt::entity parent, entt::entity child);

    /** @brief Detaches `child` from its parent, making it a root. */
    void detach(entt::entity child);

    /** @brief Unlinks and destroys `entity` and its entire subtree, emitting META_CMD_DESTROY. */
    void destroy_entity(entt::entity entity);

    /** @brief Overwrites an entity's LocalTransform. */
    void set_local_transform(entt::entity entity, const math::TRS& trs);

    /** @brief Queues META_CMD_REGISTER_ASSET on the durable command channel. */
    void register_asset(uint32_t asset_id, std::string_view uri);

    /** @brief Queues META_CMD_UNREGISTER_ASSET on the durable command channel. */
    void unregister_asset(uint32_t asset_id);

    /** @brief Queues META_CMD_HAPTIC on the durable command channel. */
    void emit_haptic(uint32_t device_instance_id, MetaHapticSlot slot,
                     float amplitude, uint32_t duration_ms);

    /** @brief Authoring/loader access to the raw ECS world. */
    [[nodiscard]] entt::registry& registry() noexcept { return registry_; }

    /** @brief Read-only access to the Phase 1 demo state. */
    [[nodiscard]] const demo::DemoState& demo_state() const noexcept { return demo_state_; }

    /** @brief Latest poses drained during the most recent step(). */
    [[nodiscard]] const std::vector<MetaPoseEvent>& latest_poses() const noexcept { return drained_poses_; }

    /** @brief Race-free snapshot of diagnostic counters (safe from any thread). */
    [[nodiscard]] EngineStatsSnapshot stats() const noexcept;

    [[nodiscard]] bool is_compiled_mode() const noexcept { return compiled_mode_; }
    [[nodiscard]] const std::string& project_root() const noexcept { return project_root_; }

private:
    struct AtomicStats {
        std::atomic<uint32_t> steps{0};
        std::atomic<uint32_t> frames_published{0};
        std::atomic<uint32_t> inputs_received{0};
        std::atomic<uint32_t> inputs_dropped{0};
        std::atomic<uint32_t> inputs_processed{0};
        std::atomic<uint32_t> poses_received{0};
        std::atomic<uint32_t> poses_dropped{0};
        std::atomic<uint32_t> poses_processed{0};
        std::atomic<uint32_t> entities_created{0};
        std::atomic<uint32_t> entities_destroyed{0};
        std::atomic<uint32_t> commands_emitted{0};
        std::atomic<float>    last_delta_time{0.0f};
    };

    struct BatchBucket {
        uint64_t key = 0;       // (uint64_t(asset_id) << 1) | cast_shadows_bit
        uint32_t asset_id = 0;
        uint32_t flags = 0;
        uint32_t count = 0;
        uint32_t cursor = 0;
    };

    void flatten_renderables_(SnapshotManager::FrameBuffer& buffer);
    void try_load_project_scene_();
    uint32_t allocate_render_handle_() noexcept;

    // Declared first: released last, and also when the constructor throws.
    log::ScopedSink log_sink_;

    entt::registry registry_;
    std::vector<entt::entity> traversal_scratch_;
    std::vector<entt::entity> destroy_scratch_;

    // Reusable per-frame staging buffers (zero steady-state heap traffic:
    // batch_lookup_ and batch_buckets_ stay warm across frames and only reset
    // per-frame counts rather than freeing hash nodes).
    std::vector<MetaInputEvent>            drained_events_;
    std::vector<MetaPoseEvent>             drained_poses_;
    std::vector<MetaRenderTransform>       flatten_scratch_;
    std::vector<uint32_t>                  flatten_bucket_indices_;
    std::vector<BatchBucket>               batch_buckets_;
    std::vector<uint32_t>                  active_buckets_;
    std::unordered_map<uint64_t, uint32_t> batch_lookup_;

    demo::DemoState demo_state_;

    SnapshotManager snapshots_;
    InputQueue      input_queue_;
    uint32_t        seen_input_drops_{0};
    PoseQueue       pose_queue_;

    AtomicStats stats_;
    uint64_t    frame_counter_{0};
    uint32_t    next_render_handle_{1}; // 0 reserved: "not host-instantiated"

    std::string     project_root_;
    bool            compiled_mode_{false};
};

} // namespace meta

#endif /* META_ENGINE_CORE_ENGINE_H */
