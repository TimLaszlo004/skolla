/**
 * @file engine.h
 * @brief SkollaEngine: headless simulation core owning the ECS world, input &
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

#ifndef SKOLLA_ENGINE_CORE_ENGINE_H
#define SKOLLA_ENGINE_CORE_ENGINE_H

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <entt/entt.hpp>

#include "animation/animation_system.h"
#include "core/demo_systems.h"
#include "core/input_queue.h"
#include "core/log.h"
#include "core/simulation_worker.h"
#include "core/snapshot_manager.h"
#include "ecs/components.h"
#include "skolla_engine/skolla_engine_c_api.h"
#include "physics/physics_world.h"
#include "ui/ui_system.h"
#include "wasm/wasm_runtime.h"

namespace skolla {

/** @brief Thread-safe snapshot copy of engine diagnostic counters. */
struct EngineStatsSnapshot {
    uint32_t steps = 0;
    uint32_t physics_steps = 0;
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

class SkollaEngine {
public:
    using FixedStepCallback = std::function<void(SkollaEngine&, float fixed_dt)>;

    /**
     * @brief Constructs the engine from a validated SkollaEngineConfig.
     * @note Thread-safety: main thread only.
     */
    explicit SkollaEngine(const SkollaEngineConfig& config);

    ~SkollaEngine();
    SkollaEngine(const SkollaEngine&) = delete;
    SkollaEngine& operator=(const SkollaEngine&) = delete;

    /** @brief Stages a batch of SkollaInputEvent records into the lock-free ring. */
    SkollaResult push_input(const SkollaInputEvent* events, uint32_t count) noexcept;

    /** @brief Stages a batch of 6DOF SkollaPoseEvent records into the lock-free ring. */
    SkollaResult push_poses(const SkollaPoseEvent* poses, uint32_t count) noexcept;

    /** @brief Advances simulation by one tick and commits to the triple buffer. */
    SkollaResult step(float delta_time);

    /** @brief Acquires the latest snapshot and drains durable commands. */
    SkollaResult swap_and_poll(SkollaFrameSnapshot* out);

    // ---- Internal C++ authoring / scene-loader API (never exposed via C-ABI) ----

    /** @brief Creates a renderable root entity with Local/WorldTransform and RootTag. */
    entt::entity create_entity(const math::TRS& local_trs, uint32_t asset_id,
                               uint32_t flags = render_flags::kVisible | render_flags::kCastShadows);

    /** @brief Re-parents `child` under `parent` (returns false on invalid/cycle). */
    bool attach(entt::entity parent, entt::entity child);

    /** @brief Detaches `child` from its parent, making it a root. */
    void detach(entt::entity child);

    /** @brief Unlinks and destroys `entity` and its entire subtree, emitting SKOLLA_CMD_DESTROY. */
    void destroy_entity(entt::entity entity);

    /** @brief Overwrites an entity's LocalTransform. */
    void set_local_transform(entt::entity entity, const math::TRS& trs);

    /** @brief Queues SKOLLA_CMD_REGISTER_ASSET on the durable command channel. */
    void register_asset(uint32_t asset_id, std::string_view uri);

    /** @brief Queues SKOLLA_CMD_UNREGISTER_ASSET on the durable command channel. */
    void unregister_asset(uint32_t asset_id);

    /** @brief Queues SKOLLA_CMD_HAPTIC on the durable command channel. */
    void emit_haptic(uint32_t device_instance_id, SkollaHapticSlot slot,
                     float amplitude, uint32_t duration_ms);

    /** @brief Queues SKOLLA_CMD_AUDIO_PLAY on the durable command channel. */
    void play_audio(uint32_t voice_id, uint32_t asset_id, SkollaAudioBus bus,
                    uint32_t play_flags, float volume = 1.0f, float pitch = 1.0f);

    /** @brief Queues SKOLLA_CMD_AUDIO_CONTROL on the durable command channel. */
    void control_audio(uint32_t voice_id_or_bus, SkollaAudioControlAction action,
                       float value = 0.0f);

    /** @brief Queues SKOLLA_CMD_AUDIO_BUS_VOLUME on the durable command channel. */
    void set_audio_bus_volume(SkollaAudioBus bus, float volume, bool muted = false);

    /** @brief Queues SKOLLA_CMD_HOST_ACTION (QUIT / RELOAD) on the durable command channel. */
    void emit_host_action(SkollaHostAction action);

    /** @brief Sets the active engine-driven camera (copied into every published snapshot). */
    void set_camera(const SkollaCameraState& camera);
    [[nodiscard]] const SkollaCameraState& camera() const noexcept { return camera_; }

    /** @brief Sets simulation time scale (0 = paused for physics/anim/scaled dt; UI stays live). */
    void set_time_scale(float scale);
    [[nodiscard]] float time_scale() const noexcept { return time_scale_; }

    // ---- Phase 2: Jolt Physics & Fixed-Timestep API (internal C++ only) ----

    /**
     * @brief Eagerly initializes the Jolt PhysicsWorld with custom settings.
     *        Otherwise PhysicsWorld is lazily initialized on first RigidBody.
     */
    void enable_physics(const physics::PhysicsWorldConfig& config = {});

    /** @brief Sets Jolt capacities. Only effective before the PhysicsWorld exists. */
    void set_physics_limits(uint32_t max_bodies, uint32_t max_body_pairs,
                            uint32_t max_contact_constraints);

    /*
     * Physics behaviour notes:
     *  - Dynamic bodies are simulated in world space: moving a parent does not
     *    drag them (teleport_body() on the parent does carry them).
     *  - Static and Kinematic bodies follow their hierarchy parent.
     *  - A solid Static collider below a Dynamic body is part of that body's
     *    compound shape: hits on it move the body, and RigidBody::mass is the
     *    total. It uses the body's friction and restitution.
     *  - Kinematic bodies and sensors below a Dynamic body stay separate: they
     *    never collide with it and add no mass or shape to it.
     *  - Kinematic bodies moved inside the fixed-step callback are
     *    interpolated; moved between steps (per frame) they render as written.
     *  - None of these calls are safe while the simulation worker is running,
     *    except from the fixed-step callback.
     */

    /** @brief Attaches RigidBody + Collider components to an existing entity. */
    bool add_rigid_body(entt::entity entity, const RigidBody& body, const Collider& collider);

    /** @brief Applies an instantaneous linear impulse (kg*m/s) to a dynamic body. */
    void apply_impulse(entt::entity entity, const math::Vec3& impulse);

    /**
     * @brief Applies a world-space force (N) to a dynamic body for the next
     *        fixed step. Calls accumulate, so drive continuous forces from the
     *        fixed-step callback.
     */
    void apply_force(entt::entity entity, const math::Vec3& force);

    /** @brief Sets linear velocity (m/s) on a dynamic body. */
    void set_linear_velocity(entt::entity entity, const math::Vec3& velocity);

    /** @brief Sets angular velocity (rad/s) on a dynamic body. */
    void set_angular_velocity(entt::entity entity, const math::Vec3& velocity);

    /**
     * @brief Teleports an entity (and its subtree) immediately in ECS + Jolt,
     *        updating PrevWorldTransform so no interpolation streak appears.
     */
    void teleport_body(entt::entity entity, const math::TRS& world_trs);

    /** @brief Configures gravity (RH Y-up, default (0, -9.81, 0)). */
    void set_gravity(const math::Vec3& gravity);
    [[nodiscard]] math::Vec3 gravity() const noexcept;

    /** @brief Configures fixed physics step size (default 1/60 s) and substep cap. */
    void set_fixed_timestep(double fixed_dt_seconds, uint32_t max_substeps = 16u);
    [[nodiscard]] double fixed_timestep() const noexcept { return fixed_dt_; }
    [[nodiscard]] float interpolation_alpha() const noexcept { return interpolation_alpha_; }

    /** @brief Enables or disables PrevWorldTransform -> WorldTransform TRS interpolation. */
    void set_interpolation_enabled(bool enabled) noexcept { interpolation_enabled_ = enabled; }
    [[nodiscard]] bool interpolation_enabled() const noexcept { return interpolation_enabled_; }

    /** @brief Optional callback invoked once per fixed physics tick (before Jolt step). */
    void set_fixed_step_callback(FixedStepCallback cb) { fixed_step_callback_ = std::move(cb); }

    /** @brief Returns Jolt body & contact counters (zeroed if physics not initialized). */
    [[nodiscard]] physics::PhysicsStats physics_stats() const noexcept;

    // ---- Phase 3: Embedded WAMR WebAssembly System Runtime API (internal C++ only) ----

    /** @brief Loads a .wasm or .aot gameplay system from an in-memory buffer. */
    bool load_wasm_system_bytes(const uint8_t* data, size_t size,
                                const wasm::WasmSystemConfig& config = {});

    /** @brief Loads a .wasm or .aot gameplay system from disk. */
    bool load_wasm_system_file(const std::string& path,
                               const wasm::WasmSystemConfig& config = {});

    /** @brief Unloads a loaded WASM gameplay system by name. */
    bool unload_wasm_system(std::string_view name);

    /**
     * @brief Builds or loads the WASM component-dependency schedule.
     *        Uses `baked_graph_path` when non-empty and valid; otherwise falls
     *        back to the runtime dependency graph builder.
     */
    bool load_wasm_schedule(const std::string& baked_graph_path = {});

    /**
     * @brief Adds the systems of a pre-loaded WasmRuntime (used by the
     *        transactional scene_loader); running systems are kept.
     * @return false, changing nothing, if they clash or cannot be scheduled.
     */
    bool merge_wasm_runtime(std::unique_ptr<wasm::WasmRuntime> staged,
                            const std::string& baked_graph_path);

    /** @brief True if any WASM system is loaded. */
    [[nodiscard]] bool has_wasm_systems() const noexcept {
        return wasm_runtime_ && !wasm_runtime_->empty();
    }

    /** @brief Returns active WASM execution schedule (variable or fixed stage). */
    [[nodiscard]] wasm::ExecutionSchedule wasm_schedule(bool fixed_step = false) const;

    /** @brief Returns metadata of loaded WASM systems for a stage (for offline baking/tests). */
    [[nodiscard]] std::vector<wasm::SystemNodeMetadata> wasm_stage_metadata(
        bool fixed_step = false) const;

    /** @brief Returns WAMR execution & copy-traffic telemetry (zeroed if unused). */
    [[nodiscard]] wasm::WasmRuntimeStats wasm_stats() const noexcept;

    // ---- Phase 4: Skeletal Animation (ozz-animation) API (internal C++ only) ----

    /** @brief Loads a binary .ozz skeleton from disk (returns handle > 0, or 0 on error). */
    uint32_t load_skeleton_file(const std::string& path);

    /** @brief Loads a binary .ozz skeleton from memory (returns handle > 0, or 0 on error). */
    uint32_t load_skeleton_memory(const uint8_t* data, size_t size);

    /** @brief Builds an ozz skeleton from a SkeletonDesc (returns handle > 0, or 0 on error). */
    uint32_t create_skeleton(const animation::SkeletonDesc& desc);

    /** @brief Saves a loaded skeleton to a binary .ozz file on disk. */
    bool save_skeleton_file(uint32_t skeleton_id, const std::string& path) const;

    /** @brief Selects the emitted joints and their order (to match a mesh's bones). */
    bool set_skeleton_bone_order(uint32_t skeleton_id, const std::vector<std::string>& joint_names);

    /** @brief Overrides inverse-bind matrices on a loaded skeleton. */
    bool set_skeleton_inverse_bind_matrices(uint32_t skeleton_id, const SkollaBoneMatrix* matrices,
                                            uint32_t count);

    /** @brief Unloads a skeleton handle. */
    bool unload_skeleton(uint32_t skeleton_id);

    /** @brief Loads a binary .ozz animation clip from disk (returns handle > 0, or 0 on error). */
    uint32_t load_animation_file(const std::string& path);

    /** @brief Loads a binary .ozz animation clip from memory (returns handle > 0, or 0 on error). */
    uint32_t load_animation_memory(const uint8_t* data, size_t size);

    /** @brief Builds an ozz animation clip from an AnimationClipDesc (returns handle > 0). */
    uint32_t create_animation(const animation::AnimationClipDesc& desc);

    /** @brief Saves a loaded animation clip to a binary .ozz file on disk. */
    bool save_animation_file(uint32_t clip_id, const std::string& path) const;

    /** @brief Unloads an animation clip handle. */
    bool unload_animation(uint32_t clip_id);

    /** @brief Attaches a SkinnedMesh component to an existing renderable entity. */
    bool attach_skinned_mesh(entt::entity entity, const SkinnedMesh& skinned);

    /** @brief The animation system, or null if nothing has needed it yet. */
    [[nodiscard]] const animation::AnimationSystem* animation_system() const noexcept {
        return animation_system_.get();
    }

    /**
     * @brief Adds the assets of a pre-validated AnimationSystem (used by the
     *        transactional scene_loader); already loaded assets are kept.
     */
    void merge_animation_system(std::unique_ptr<animation::AnimationSystem> staged);

    [[nodiscard]] uint32_t skeleton_joint_count(uint32_t skeleton_id) const noexcept;
    [[nodiscard]] uint32_t skeleton_bone_count(uint32_t skeleton_id) const noexcept;
    [[nodiscard]] float    animation_duration(uint32_t clip_id) const noexcept;
    [[nodiscard]] animation::AnimationStats animation_stats() const noexcept;

    // ---- Phase 4: UI Layout & Rendering (RmlUi) API (internal C++ only) ----

    /** @brief Eagerly initializes the headless RmlUi context with the given viewport. */
    void enable_ui(int32_t width = 1280, int32_t height = 720, float dp_ratio = 1.0f);

    /**
     * @brief Resizes the virtual UI viewport and density-independent pixel ratio.
     *        A host's SKOLLA_INPUT_VIEWPORT events override this.
     */
    void set_ui_viewport(int32_t width, int32_t height, float dp_ratio = 1.0f);

    /** @brief Pre-registers external UI image dimensions and host asset ID (zero disk I/O). */
    void register_ui_texture_metadata(const std::string& uri, uint32_t asset_id,
                                      int32_t width, int32_t height);

    /** @brief Registers a font face with RmlUi's headless font engine. */
    bool load_ui_font_face(const std::string& path, bool fallback = false);

    /** @brief Loads and optionally shows an .rml document from disk. */
    bool load_ui_document_file(const std::string& path, bool show = true);

    /** @brief Loads and optionally shows an RML document from memory. */
    bool load_ui_document_rml(const std::string& rml,
                              const std::string& source_url = "[memory]",
                              bool show = true);

    /** @brief Unloads all active UI documents. */
    void unload_all_ui_documents();

    /** @brief Updates inner RML/text of a DOM element by id. */
    bool set_ui_element_text(const std::string& element_id, const std::string& rml_or_text);

    /** @brief Reads inner RML/text of a DOM element by id. */
    [[nodiscard]] std::string get_ui_element_text(const std::string& element_id) const;

    /** @brief Reads the value of an <input> / <textarea> element by id. */
    [[nodiscard]] std::string get_ui_input_value(const std::string& element_id) const;

    /** @brief Sets the value of an <input> / <textarea> / <select> element by id. */
    bool set_ui_input_value(const std::string& element_id, const std::string& value);

    /** @brief Sets an inline RCSS property on a DOM element by id. */
    bool set_ui_element_property(const std::string& element_id,
                                 const std::string& property,
                                 const std::string& value);

    /** @brief Adds or removes a CSS class on a DOM element by id. */
    bool set_ui_element_class(const std::string& element_id, const std::string& class_name,
                              bool active);

    /** @brief Focuses the DOM element matching `element_id` for keyboard/gamepad navigation. */
    bool focus_ui_element(const std::string& element_id);

    /** @brief Releases UI focus back to gameplay. */
    void blur_ui_focus();

    /** @brief Reads scrollLeft / scrollTop of a DOM element by id. */
    bool get_ui_element_scroll(const std::string& element_id,
                               float& out_scroll_left, float& out_scroll_top) const;

    /** @brief Registers the DOM event callback for bound UI elements. */
    void set_ui_event_callback(ui::UiEventCallback cb);

    /** @brief Binds an RmlUi DOM event (e.g. "click", "change", "submit") on `element_id`. */
    bool bind_ui_event(const std::string& element_id, const std::string& event_type);

    /** @brief Retrieves RGBA pixel data of an RmlUi-generated texture (e.g. font atlas). */
    bool get_ui_generated_texture(uint32_t texture_id, ui::UiTextureData& out) const;

    /** @brief The UI system, or null if nothing has needed it yet. */
    [[nodiscard]] ui::UiSystem* ui_system() noexcept { return ui_system_.get(); }

    /**
     * @brief Creates a UiSystem configured for this engine but not yet part of
     *        it, for the scene_loader to validate documents in.
     */
    [[nodiscard]] std::unique_ptr<ui::UiSystem> make_ui_system(int32_t width, int32_t height,
                                                              float dp_ratio) const;

    /** @brief Installs a UiSystem from make_ui_system(); the engine must have none. */
    void install_ui_system(std::unique_ptr<ui::UiSystem> ui);

    /** @brief Id of the focused UI element, for code reacting to menu navigation. */
    [[nodiscard]] std::string get_ui_focused_element_id() const {
        return ui_system_ ? ui_system_->focused_element_id() : std::string{};
    }

    /** @brief Current SkollaUIStateFlags (what SKOLLA_CMD_UI_STATE reports). */
    [[nodiscard]] uint32_t ui_input_state() const noexcept {
        return ui_system_ ? ui_system_->input_state() : 0u;
    }

    [[nodiscard]] ui::UiStats ui_stats() const noexcept;

    // ---- Phase 2: Dedicated Simulation Worker Thread API ----

    /** @brief Starts an internal thread calling step() at `target_hz` concurrently with poll(). */
    bool start_sim_worker(double target_hz = 60.0);

    /** @brief Stops and joins the dedicated simulation worker thread. */
    void stop_sim_worker() noexcept;

    /** @brief True while the dedicated simulation worker thread is active. */
    [[nodiscard]] bool is_sim_worker_running() const noexcept { return sim_worker_.is_running(); }

    /** @brief Authoring/loader access to the raw ECS world. */
    [[nodiscard]] entt::registry& registry() noexcept { return registry_; }

    /** @brief Read-only access to the Phase 1 demo state. */
    [[nodiscard]] const demo::DemoState& demo_state() const noexcept { return demo_state_; }

    /** @brief Latest poses drained during the most recent step(). */
    [[nodiscard]] const std::vector<SkollaPoseEvent>& latest_poses() const noexcept { return drained_poses_; }

    /** @brief Race-free snapshot of diagnostic counters (safe from any thread). */
    [[nodiscard]] EngineStatsSnapshot stats() const noexcept;

    /** @brief This engine's log callback registration, for log::SinkContext. */
    [[nodiscard]] const log::ScopedSink& log_sink() const noexcept { return log_sink_; }

    [[nodiscard]] bool is_compiled_mode() const noexcept { return compiled_mode_; }
    [[nodiscard]] const std::string& project_root() const noexcept { return project_root_; }

private:
    struct AtomicStats {
        std::atomic<uint32_t> steps{0};
        std::atomic<uint32_t> physics_steps{0};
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
        uint64_t key = 0;       // (uint64_t(asset_id) << 2) | (shadow_bit << 1) | skinned_bit
        uint32_t asset_id = 0;
        uint32_t flags = 0;
        uint32_t count = 0;
        uint32_t cursor = 0;
    };

    SkollaResult step_internal_(float delta_time);
    void apply_viewport_events_();
    void apply_host_viewport_(int32_t& width, int32_t& height, float& dp_ratio) const noexcept;
    void ensure_physics_world_();
    void ensure_wasm_runtime_();
    void ensure_animation_system_();
    void ensure_ui_system_();
    void wire_ui_host_callbacks_();
    void announce_ui_changes_();
    void run_fixed_physics_step_(float fixed_dt);
    void sync_bodies_(); // composition, spawns, compound shapes
    void spawn_body_now_(entt::entity entity);
    void mark_composition_dirty_(entt::entity entity);
    void on_destroy_physics_handle_(entt::registry& reg, entt::entity e) noexcept;
    void on_destroy_skinned_mesh_(entt::registry& reg, entt::entity e) noexcept;
    void flatten_renderables_(SnapshotManager::FrameBuffer& buffer);
    void evaluate_bones_(SnapshotManager::FrameBuffer& buffer, const std::vector<uint32_t>& rigs);
    void try_load_project_scene_();
    uint32_t allocate_render_handle_() noexcept;

    // Member destruction runs in reverse order:
    //  1) sim_worker_ stops & joins FIRST (no concurrent access to any member).
    //  2) ui_system_ shuts down RmlUi context/resources while log_sink_ is live.
    //  3) wasm_runtime_ shuts down loaded WASM modules cleanly before ECS/physics.
    //  4) registry_ releases its storages (no on_destroy signals are fired).
    //  5) animation_system_ releases ozz rigs/contexts cleanly.
    //  6) physics_world_ frees all Jolt bodies & releases the global ref-count.
    //  7) log_sink_ unregisters LAST (even if constructor throws).
    log::ScopedSink log_sink_;
    // Emplaced by ~SkollaEngine so member teardown logs to this engine.
    std::optional<log::SinkContext> teardown_log_context_;

    physics::PhysicsWorldConfig                 physics_config_{};
    std::unique_ptr<physics::PhysicsWorld>      physics_world_;
    std::unique_ptr<animation::AnimationSystem> animation_system_;
    bool composition_dirty_{false}; // hierarchy or body types changed

    entt::registry registry_;
    std::unique_ptr<wasm::WasmRuntime> wasm_runtime_;
    std::vector<entt::entity> traversal_scratch_;
    std::vector<entt::entity> destroy_scratch_;

    // Reusable per-frame staging buffers (zero steady-state heap traffic:
    // batch_lookup_ and batch_buckets_ stay warm across frames and only reset
    // per-frame counts rather than freeing hash nodes).
    std::vector<SkollaInputEvent>            drained_events_;
    std::vector<SkollaPoseEvent>             drained_poses_;
    std::vector<SkollaWasmUiEvent>           drained_ui_events_;
    // Events not yet seen by fixed-step WASM systems: a step can run zero or
    // several fixed ticks, and each event must reach exactly one of them.
    std::vector<SkollaInputEvent>            fixed_events_;
    std::vector<SkollaPoseEvent>             fixed_poses_;
    std::vector<SkollaWasmUiEvent>           fixed_ui_events_;
    std::vector<SkollaRenderTransform>       flatten_scratch_;
    std::vector<uint32_t>                  flatten_bucket_indices_;
    std::vector<uint32_t> flatten_rigs_;  // rig index per flattened transform
    std::vector<uint32_t> batched_rigs_;  // same, in final batch order
    std::vector<BatchBucket>               batch_buckets_;
    std::vector<uint32_t>                  active_buckets_;
    std::unordered_map<uint64_t, uint32_t> batch_lookup_;

    demo::DemoState demo_state_;

    // Fixed-timestep physics accumulator (60 Hz default, double precision).
    double            fixed_dt_{1.0 / 60.0};
    double            physics_accumulator_{0.0};
    uint32_t          max_physics_substeps_{16u};
    float             interpolation_alpha_{1.0f};
    bool              interpolation_enabled_{true};
    FixedStepCallback fixed_step_callback_;

    SnapshotManager snapshots_;
    InputQueue      input_queue_;
    uint32_t        seen_input_drops_{0};
    PoseQueue       pose_queue_;

    AtomicStats stats_;
    uint64_t    frame_counter_{0};
    uint32_t    next_render_handle_{1}; // 0 reserved: "not host-instantiated"

    std::string     project_root_;
    bool            compiled_mode_{false};
    SkollaCameraState camera_{};
    float           time_scale_{1.0f};

    // Window size last reported by the host; overrides scene and API viewports.
    struct HostViewport {
        int32_t width;
        int32_t height;
        float   dp_ratio; // 0 = the host left it to the scene
    };
    std::optional<HostViewport> host_viewport_;

    // UI state the host was last told about (SKOLLA_CMD_UI_STATE / UI_VIEWPORT).
    uint32_t announced_ui_state_{0};
    uint32_t announced_ui_width_{0};
    uint32_t announced_ui_height_{0};
    uint32_t announced_ui_dp_milli_{0};

    // Destroyed right after sim_worker_ so RmlUi teardown runs while snapshots_,
    // stats_, and log_sink_ are all still alive.
    std::unique_ptr<ui::UiSystem> ui_system_;

    // Declared LAST so ~SkollaEngine() always stops & joins it FIRST.
    SimulationWorker sim_worker_;
};

} // namespace skolla

#endif /* SKOLLA_ENGINE_CORE_ENGINE_H */
