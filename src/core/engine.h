/**
 * @file engine.h
 * @brief MetaEngine: headless simulation core owning the ECS world, input
 *        staging, hierarchy propagation, and snapshot publishing.
 *
 * Lifecycle & threading model (Phase 1):
 *  - The host drives the loop: push_input (any single producer thread) ->
 *    step (simulation pacing) -> swap_and_poll (frame boundary).
 *  - Simulation currently runs on the thread that calls step(); the
 *    SnapshotManager's double-buffer design already separates "write frame
 *    N+1" from "read frame N" so a dedicated worker thread (Phase 2+) slots
 *    in without changing the C-ABI contract.
 *
 * Memory ownership: the engine owns the registry, both snapshot buffers and
 * every pointer inside a published MetaFrameSnapshot.
 */

#ifndef META_ENGINE_CORE_ENGINE_H
#define META_ENGINE_CORE_ENGINE_H

#include <cstdint>
#include <string>
#include <vector>

#include <entt/entt.hpp>

#include "core/demo_systems.h"
#include "core/input_queue.h"
#include "core/snapshot_manager.h"
#include "ecs/components.h"
#include "meta_engine/meta_engine_c_api.h"

namespace meta {

/** @brief Engine counters exposed to the test harness/debug UIs (Phase 1). */
struct EngineStats {
    uint32_t steps = 0;              /**< Completed meta_engine_step() calls. */
    uint32_t frames_published = 0;   /**< Completed meta_engine_swap_and_poll() calls. */
    uint32_t inputs_received = 0;    /**< Events accepted into the input queue. */
    uint32_t inputs_dropped = 0;     /**< Events dropped (queue full). */
    uint32_t inputs_processed = 0;   /**< Events drained by the simulation. */
    uint32_t entities_created = 0;   /**< Entities spawned through create_entity(). */
    uint32_t entities_destroyed = 0;/**< Entities destroyed through destroy_entity(). */
    uint32_t commands_emitted = 0;  /**< Lifecycle commands written into snapshots. */
    float last_delta_time = 0.0f;    /**< Last delta passed to step(). */
};

class MetaEngine {
public:
    /**
     * @brief Constructs the engine.
     * @param project_root   Filesystem root of the game project (used by
     *                       later phases to locate .wasm/.rml/.glb content);
     *                       empty string is legal for API-driven use.
     * @param compiled_mode  true = Compiled Mode, false = Interpreted Mode.
     * @note Thread-safety: main thread only.
     */
    MetaEngine(std::string project_root, bool compiled_mode);

    ~MetaEngine() = default;
    MetaEngine(const MetaEngine&) = delete;
    MetaEngine& operator=(const MetaEngine&) = delete;

    /**
     * @brief Stages a batch of raw input events into the lock-free queue.
     * @note Thread-safety: single producer thread, concurrent with step().
     * @return Number of events actually staged (others dropped, counted in
     *         stats().inputs_dropped).
     */
    uint32_t push_input(const MetaInputEvent* events, uint32_t count);

    /**
     * @brief Advances the simulation one frame: drains input, propagates the
     *        hierarchy, rebuilds the write-side snapshot buffer.
     * @note Thread-safety: simulation thread only.
     */
    void step(float delta_time);

    /**
     * @brief Publishes the freshly built frame (atomic buffer flip) and
     *        copies its snapshot POD into `out`.
     * @note Thread-safety: host frame-boundary thread only.
     */
    void swap_and_poll(MetaFrameSnapshot* out);

    // ---- Authoring / test-side API (internal C++, never crosses the C-ABI
    // as per-entity calls; scene files and WASM systems are the production
    // population paths in later phases). ------------------------------------

    /**
     * @brief Creates a renderable entity with a local TRS and returns it.
     * @note Thread-safety: simulation/authoring thread only.
     */
    entt::entity create_entity(const math::TRS& local_trs, uint32_t asset_id,
                               uint32_t flags = render_flags::kVisible | render_flags::kCastShadows);

    /**
     * @brief Re-parents `child` under `parent` (hierarchy topology change).
     * @note Thread-safety: simulation/authoring thread only.
     */
    void attach(entt::entity parent, entt::entity child);

    /**
     * @brief Destroys `entity` and its whole subtree, queueing one
     *        META_CMD_DESTROY per host-instantiated renderable.
     * @note Thread-safety: simulation/authoring thread only.
     */
    void destroy_entity(entt::entity entity);

    /** @brief Sets the local TRS of an entity (authoring / animation paths). */
    void set_local_transform(entt::entity entity, const math::TRS& trs);

    /**
     * @brief Authoring/loader access to the raw ECS world.
     *
     * Deliberately NOT exposed through the C-ABI (no per-entity FFI): this is
     * the seam the scene loader (Interpreted Mode) and, later, the WASM
     * batch runtime use to populate and mutate component storage.
     * @note Thread-safety: authoring/simulation thread only.
     */
    [[nodiscard]] entt::registry& registry() { return registry_; }

    /**
     * @brief Declares a host asset: queues META_CMD_REGISTER_ASSET with the
     *        name/URI carried in the snapshot string arena (plan rule 4.5 -
     *        the engine never blocks on the host's async load).
     * @note Thread-safety: authoring thread only.
     */
    void register_asset(uint32_t asset_id, const std::string& name);

    /** @brief Read-only access to the demo placeholder state (tests/Unity HUD). */
    [[nodiscard]] const demo::DemoState& demo_state() const { return demo_state_; }

    /** @brief Read-only engine counters (any thread; values are advisory). */
    [[nodiscard]] const EngineStats& stats() const { return stats_; }

    /** @brief Operating mode flag passed at creation. */
    [[nodiscard]] bool is_compiled_mode() const { return compiled_mode_; }

    /** @brief Project root path passed at creation (later-phase asset base). */
    [[nodiscard]] const std::string& project_root() const { return project_root_; }

private:
    /** @brief Emits META_CMD_INSTANTIATE for renderables the host has not
     *         seen yet, and appends all renderables to the flat transform
     *         array (the plan's single-batch hot path). */
    void flatten_renderables_(SnapshotManager::FrameBuffer& buffer);

    /** @brief Applies pending REGISTER_ASSET strings to the snapshot's
     *         string arena and patches their command path offsets. */
    void flush_pending_asset_strings_(SnapshotManager::FrameBuffer& buffer);

    /** @brief Loads <project_root>/meta_scene.txt if present (Interpreted
     *         Mode content; API-driven projects simply have no file). */
    void try_load_project_scene_();

    entt::registry registry_;
    std::vector<entt::entity> roots_;              // hierarchy roots (maintained on attach/detach)
    std::vector<entt::entity> traversal_scratch_;  // reusable DFS stack (no per-frame alloc)
    std::vector<entt::entity> destroy_scratch_;    // reusable subtree collection buffer

    /** Lifecycle commands accumulated between steps (destroy may be called
     *  mid-frame; commands must survive until the next snapshot build). */
    std::vector<MetaCommand> pending_commands_;

    /** REGISTER_ASSET commands paired with their string payloads; offsets
     *  are patched when the snapshot's string arena is assembled (the arena
     *  is per-frame, so offsets cannot be final before then). */
    std::vector<std::pair<MetaCommand, std::string>> pending_asset_strings_;

    /** Input events drained in the current step, handed to the demo
     *  placeholder systems in one bulk pass. Reused buffer (no per-frame
     *  allocation). */
    std::vector<MetaInputEvent> drained_events_;

    /** Phase 1 placeholder gameplay state (see demo_systems.h). */
    demo::DemoState demo_state_;

    SnapshotManager snapshots_;
    InputQueue input_queue_;

    EngineStats stats_;
    uint32_t next_render_handle_ = 1; // 0 reserved: "not host-instantiated yet"

    std::string project_root_;
    bool compiled_mode_ = false;
};

} // namespace meta

#endif /* META_ENGINE_CORE_ENGINE_H */
