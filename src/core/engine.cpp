/**
 * @file engine.cpp
 * @brief MetaEngine implementation: per-frame simulation pipeline.
 */

#include "core/engine.h"

#include <algorithm>
#include <cmath>

#include "core/log.h"
#include "core/scene_loader.h"
#include "ecs/hierarchy.h"

namespace meta {

namespace {
// Upper bound on a single step's delta_time (protects against OS sleep or
// debugger-pause spikes blowing up integration).
constexpr float kMaxDeltaTimeSeconds = 0.25f;

/** @brief Appends `src`, discarding the oldest entries beyond `cap` (no ticks while paused). */
template <typename T>
void append_capped(std::vector<T>& dst, const std::vector<T>& src, size_t cap) {
    dst.insert(dst.end(), src.begin(), src.end());
    if (dst.size() > cap) {
        dst.erase(dst.begin(), dst.end() - static_cast<std::ptrdiff_t>(cap));
    }
}

void mark_spawn_pending(entt::registry& registry, entt::entity e) {
    registry.emplace_or_replace<SpawnPendingTag>(e);
}

void mark_compound_dirty(entt::registry& registry, entt::entity e) {
    const entt::entity owner = registry.get<CompoundPart>(e).owner;
    if (registry.valid(owner)) { // false while the whole body is being destroyed
        registry.emplace_or_replace<CompoundRebuildTag>(owner);
    }
}
} // namespace

MetaEngine::MetaEngine(const MetaEngineConfig& config)
    : log_sink_(config.log_callback, config.log_user_data),
      project_root_(config.project_root_path != nullptr ? config.project_root_path : ""),
      compiled_mode_(config.is_compiled_mode != 0u) {
    const log::SinkContext log_context(log_sink_);
    registry_.on_destroy<PhysicsBodyHandle>()
        .connect<&MetaEngine::on_destroy_physics_handle_>(this);
    registry_.on_construct<RigidBody>().connect<&mark_spawn_pending>();
    registry_.on_update<RigidBody>().connect<&mark_spawn_pending>();
    registry_.on_construct<CompoundPart>().connect<&mark_compound_dirty>();
    registry_.on_destroy<CompoundPart>().connect<&mark_compound_dirty>();
    // Exists up front: signals must not create storages during destroy().
    (void)registry_.storage<CompoundRebuildTag>();

    if (project_root_.empty()) {
        META_LOG_WARN("engine created without a project root; "
                      "content-driven features (wasm/hierarchy/UI files) will be unavailable");
    } else {
        try_load_project_scene_();
    }

    if ((config.flags & static_cast<uint32_t>(META_CONFIG_ASYNC_SIM_THREAD)) != 0u) {
        (void)start_sim_worker(1.0 / fixed_dt_);
    }
}

MetaEngine::~MetaEngine() {
    teardown_log_context_.emplace(log_sink_);
    // Stop the simulation worker FIRST so no concurrent step() touches the
    // ECS registry, PhysicsWorld, or SnapshotManager during teardown.
    sim_worker_.stop();
}

void MetaEngine::on_destroy_physics_handle_(entt::registry& reg, entt::entity e) noexcept {
    if (physics_world_) {
        const auto& handle = reg.get<PhysicsBodyHandle>(e);
        physics_world_->destroy_body(handle.body_id);
    }
}

void MetaEngine::ensure_physics_world_() {
    if (!physics_world_) {
        physics_world_ = std::make_unique<physics::PhysicsWorld>(physics_config_);
    }
}

void MetaEngine::ensure_wasm_runtime_() {
    if (!wasm_runtime_) {
        wasm_runtime_ = std::make_unique<wasm::WasmRuntime>(compiled_mode_);
    }
}

bool MetaEngine::load_wasm_system_bytes(const uint8_t* data, size_t size,
                                        const wasm::WasmSystemConfig& config) {
    const log::SinkContext log_context(log_sink_);
    ensure_wasm_runtime_();
    return wasm_runtime_->load_system_bytes(data, size, config);
}

bool MetaEngine::load_wasm_system_file(const std::string& path,
                                       const wasm::WasmSystemConfig& config) {
    const log::SinkContext log_context(log_sink_);
    ensure_wasm_runtime_();
    return wasm_runtime_->load_system_file(path, config);
}

bool MetaEngine::unload_wasm_system(std::string_view name) {
    const log::SinkContext log_context(log_sink_);
    if (!wasm_runtime_) {
        return false;
    }
    return wasm_runtime_->unload_system(name);
}

bool MetaEngine::load_wasm_schedule(const std::string& baked_graph_path) {
    const log::SinkContext log_context(log_sink_);
    if (!wasm_runtime_) {
        return true;
    }
    return wasm_runtime_->rebuild_schedule(baked_graph_path);
}

void MetaEngine::install_wasm_runtime(std::unique_ptr<wasm::WasmRuntime> runtime) noexcept {
    wasm_runtime_ = std::move(runtime);
}

wasm::ExecutionSchedule MetaEngine::wasm_schedule(bool fixed_step) const {
    if (!wasm_runtime_) {
        return {};
    }
    return wasm_runtime_->active_schedule(fixed_step);
}

std::vector<wasm::SystemNodeMetadata> MetaEngine::wasm_stage_metadata(bool fixed_step) const {
    if (!wasm_runtime_) {
        return {};
    }
    return wasm_runtime_->stage_metadata(fixed_step);
}

wasm::WasmRuntimeStats MetaEngine::wasm_stats() const noexcept {
    if (!wasm_runtime_) {
        return {};
    }
    return wasm_runtime_->stats();
}

void MetaEngine::enable_physics(const physics::PhysicsWorldConfig& config) {
    physics_config_ = config;
    if (!physics_world_) {
        physics_world_ = std::make_unique<physics::PhysicsWorld>(physics_config_);
    } else {
        physics_world_->set_gravity(config.gravity);
    }
}

void MetaEngine::set_physics_limits(uint32_t max_bodies, uint32_t max_body_pairs,
                                    uint32_t max_contact_constraints) {
    if (physics_world_) {
        META_LOG_WARN("set_physics_limits: ignored, the PhysicsWorld already exists");
        return;
    }
    physics_config_.max_bodies = max_bodies;
    physics_config_.max_body_pairs = max_body_pairs;
    physics_config_.max_contact_constraints = max_contact_constraints;
}

void MetaEngine::sync_bodies_() {
    if (composition_dirty_) {
        physics_world_->refresh_composition(registry_);
        composition_dirty_ = false;
    }
    physics_world_->sync_spawns(registry_);
    physics_world_->update_compounds(registry_, true);
}

void MetaEngine::mark_composition_dirty_(entt::entity entity) {
    // A childless entity without a body cannot change who belongs to whom.
    if (registry_.valid(entity) &&
        (registry_.all_of<RigidBody>(entity) || hierarchy::has_children(registry_, entity))) {
        composition_dirty_ = true;
    }
}

bool MetaEngine::add_rigid_body(entt::entity entity, const RigidBody& body,
                                const Collider& collider) {
    if (!registry_.valid(entity) || !registry_.all_of<LocalTransform, WorldTransform>(entity)) {
        META_LOG_WARN("add_rigid_body: invalid or transform-less entity %u",
                      static_cast<uint32_t>(entt::to_integral(entity)));
        return false;
    }
    if (!std::isfinite(body.mass) || !math::is_finite(body.linear_velocity) ||
        !math::is_finite(body.angular_velocity) || !math::is_finite(collider.half_extents)) {
        META_LOG_WARN("add_rigid_body: non-finite parameters for entity %u",
                      static_cast<uint32_t>(entt::to_integral(entity)));
        return false;
    }
    registry_.emplace_or_replace<RigidBody>(entity, body);
    registry_.emplace_or_replace<Collider>(entity, collider);
    // If replacing an existing body, destroy old handle so sync_spawns recreates it.
    registry_.remove<PhysicsBodyHandle, CompoundPart, StaticBodyTag, KinematicBodyTag,
                     CarriedBodyTag, TeleportPendingTag, MovedBodyTag>(entity);
    if (hierarchy::has_children(registry_, entity)) {
        composition_dirty_ = true; // its descendants may belong elsewhere now
    }
    if (body.motion_type != BodyMotionType::Static) {
        registry_.emplace_or_replace<PrevWorldTransform>(
            entity, registry_.get<const WorldTransform>(entity).trs);
    } else {
        registry_.remove<PrevWorldTransform>(entity);
    }
    return true;
}

void MetaEngine::spawn_body_now_(entt::entity entity) {
    if (registry_.all_of<PhysicsBodyHandle>(entity) ||
        !registry_.all_of<LocalTransform, WorldTransform>(entity)) {
        return;
    }
    // Only this entity: a whole-world pass per new body would make spawning
    // many of them quadratic.
    registry_.get<WorldTransform>(entity).trs =
        hierarchy::resolve_world_transform(registry_, entity, traversal_scratch_);
    physics_world_->sync_spawns(registry_, entity);
}

void MetaEngine::apply_impulse(entt::entity entity, const math::Vec3& impulse) {
    if (!registry_.valid(entity) || !registry_.all_of<RigidBody, Collider>(entity)) {
        return;
    }
    if (!math::is_finite(impulse)) {
        META_LOG_WARN("apply_impulse: rejected non-finite impulse");
        return;
    }
    ensure_physics_world_();
    spawn_body_now_(entity);
    if (const auto* handle = registry_.try_get<PhysicsBodyHandle>(entity)) {
        physics_world_->apply_impulse(handle->body_id, impulse);
    }
}

void MetaEngine::apply_force(entt::entity entity, const math::Vec3& force) {
    if (!registry_.valid(entity) || !registry_.all_of<RigidBody, Collider>(entity)) {
        return;
    }
    if (!math::is_finite(force)) {
        META_LOG_WARN("apply_force: rejected non-finite force");
        return;
    }
    ensure_physics_world_();
    spawn_body_now_(entity);
    if (const auto* handle = registry_.try_get<PhysicsBodyHandle>(entity)) {
        physics_world_->apply_force(handle->body_id, force);
    }
}

void MetaEngine::set_linear_velocity(entt::entity entity, const math::Vec3& velocity) {
    if (!registry_.valid(entity) || !registry_.all_of<RigidBody>(entity)) {
        return;
    }
    if (!math::is_finite(velocity)) {
        META_LOG_WARN("set_linear_velocity: rejected non-finite velocity");
        return;
    }
    registry_.get<RigidBody>(entity).linear_velocity = velocity;
    if (physics_world_) {
        if (const auto* handle = registry_.try_get<PhysicsBodyHandle>(entity)) {
            physics_world_->set_linear_velocity(handle->body_id, velocity);
        }
    }
}

void MetaEngine::set_angular_velocity(entt::entity entity, const math::Vec3& velocity) {
    if (!registry_.valid(entity) || !registry_.all_of<RigidBody>(entity)) {
        return;
    }
    if (!math::is_finite(velocity)) {
        META_LOG_WARN("set_angular_velocity: rejected non-finite velocity");
        return;
    }
    registry_.get<RigidBody>(entity).angular_velocity = velocity;
    if (physics_world_) {
        if (const auto* handle = registry_.try_get<PhysicsBodyHandle>(entity)) {
            physics_world_->set_angular_velocity(handle->body_id, velocity);
        }
    }
}

void MetaEngine::teleport_body(entt::entity entity, const math::TRS& world_trs) {
    if (!registry_.valid(entity) || !registry_.all_of<LocalTransform, WorldTransform>(entity)) {
        return;
    }
    if (!math::is_finite(world_trs)) {
        META_LOG_WARN("teleport_body: rejected non-finite transform");
        return;
    }
    math::TRS sanitized = world_trs;
    sanitized.rotation = math::quat_normalize(sanitized.rotation);

    registry_.get<WorldTransform>(entity).trs = sanitized;
    const auto* hnode = registry_.try_get<const HierarchyNode>(entity);
    if (hnode != nullptr && hnode->parent != entt::null && registry_.valid(hnode->parent) &&
        registry_.all_of<LocalTransform, WorldTransform>(hnode->parent)) {
        // Not the parent's WorldTransform: it may have moved since the last step.
        const math::TRS parent_world =
            hierarchy::resolve_world_transform(registry_, hnode->parent, traversal_scratch_);
        registry_.get<LocalTransform>(entity).trs = math::inverse_compose(parent_world, sanitized);
    } else {
        registry_.get<LocalTransform>(entity).trs = sanitized;
    }

    hierarchy::sync_subtree_teleport(registry_, entity, traversal_scratch_);

    // Every body in the subtree moved with it, so move them in Jolt as well.
    destroy_scratch_.clear();
    hierarchy::collect_subtree(registry_, entity, destroy_scratch_);
    for (const entt::entity e : destroy_scratch_) {
        auto* handle = registry_.try_get<PhysicsBodyHandle>(e);
        if (handle == nullptr || !physics_world_) {
            continue;
        }
        const math::TRS& world = registry_.get<const WorldTransform>(e).trs;
        physics_world_->set_body_transform(handle->body_id, world.position, world.rotation);
        handle->needs_teleport = false;
        handle->frame_driven = false;
        handle->synced_position = world.position;
        handle->synced_rotation = world.rotation;
    }
}

void MetaEngine::set_gravity(const math::Vec3& gravity) {
    if (!math::is_finite(gravity)) {
        META_LOG_WARN("set_gravity: rejected non-finite gravity");
        return;
    }
    physics_config_.gravity = gravity;
    if (physics_world_) {
        physics_world_->set_gravity(gravity);
    }
}

math::Vec3 MetaEngine::gravity() const noexcept {
    if (physics_world_) {
        return physics_world_->gravity();
    }
    return physics_config_.gravity;
}

void MetaEngine::set_fixed_timestep(double fixed_dt_seconds, uint32_t max_substeps) {
    if (!std::isfinite(fixed_dt_seconds) || fixed_dt_seconds <= 1e-5 || fixed_dt_seconds > 0.25) {
        META_LOG_WARN("set_fixed_timestep: rejected invalid fixed_dt=%f", fixed_dt_seconds);
        return;
    }
    fixed_dt_ = fixed_dt_seconds;
    max_physics_substeps_ = std::max(1u, max_substeps);
}

physics::PhysicsStats MetaEngine::physics_stats() const noexcept {
    if (!physics_world_) {
        return {};
    }
    return physics_world_->stats();
}

bool MetaEngine::start_sim_worker(double target_hz) {
    return sim_worker_.start(
        [this](float dt) {
            const log::SinkContext log_context(log_sink_);
            try {
                (void)step_internal_(dt);
            } catch (const std::exception& e) { // logged here, while routed to this engine
                META_LOG_ERROR("SimulationWorker: exception in step: %s", e.what());
            }
        },
        target_hz);
}

void MetaEngine::stop_sim_worker() noexcept {
    sim_worker_.stop();
}

void MetaEngine::try_load_project_scene_() {
    const std::string scene_path = project_root_ + "/meta_scene.txt";
    const uint32_t created = scene::load_scene_file(*this, scene_path);
    if (created > 0u) {
        META_LOG_INFO("project: loaded %u entities from %s", created, scene_path.c_str());
    }
}

uint32_t MetaEngine::allocate_render_handle_() noexcept {
    uint32_t handle = next_render_handle_++;
    if (handle == 0u) {
        // Reserve 0 across 32-bit wrap-around.
        handle = next_render_handle_++;
    }
    return handle;
}

void MetaEngine::register_asset(uint32_t asset_id, std::string_view uri) {
    snapshots_.push_register_asset(asset_id, uri);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

void MetaEngine::unregister_asset(uint32_t asset_id) {
    MetaCommand cmd{};
    cmd.type = static_cast<uint32_t>(META_CMD_UNREGISTER_ASSET);
    cmd.handle_id = asset_id;
    snapshots_.push_command(cmd);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

void MetaEngine::emit_haptic(uint32_t device_instance_id, MetaHapticSlot slot,
                             float amplitude, uint32_t duration_ms) {
    float clamped = (std::isfinite(amplitude) && amplitude > 0.0f) ? amplitude : 0.0f;
    if (clamped > 1.0f) {
        clamped = 1.0f;
    }
    const uint32_t amp_u16 = static_cast<uint32_t>(std::lround(clamped * 65535.0f));
    MetaCommand cmd{};
    cmd.type = static_cast<uint32_t>(META_CMD_HAPTIC);
    cmd.handle_id = device_instance_id;
    cmd.secondary_id = (static_cast<uint32_t>(slot) << 16u) | (amp_u16 & 0xFFFFu);
    cmd.payload = duration_ms;
    snapshots_.push_command(cmd);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

entt::entity MetaEngine::create_entity(const math::TRS& local_trs, uint32_t asset_id,
                                       uint32_t flags) {
    const entt::entity entity = registry_.create();
    registry_.emplace<RootTag>(entity);
    registry_.emplace<LocalTransform>(entity, local_trs);
    registry_.emplace<WorldTransform>(entity, local_trs);
    registry_.emplace<Renderable>(entity, asset_id, flags);
    stats_.entities_created.fetch_add(1u, std::memory_order_relaxed);
    return entity;
}

bool MetaEngine::attach(entt::entity parent, entt::entity child) {
    if (!hierarchy::attach_child(registry_, parent, child)) {
        return false;
    }
    mark_composition_dirty_(child);
    return true;
}

void MetaEngine::detach(entt::entity child) {
    hierarchy::detach_child(registry_, child);
    mark_composition_dirty_(child);
    if (registry_.valid(child)) {
        registry_.remove<PrevLocalTransform>(child);
    }
}

void MetaEngine::destroy_entity(entt::entity entity) {
    if (!registry_.valid(entity)) {
        META_LOG_WARN("destroy_entity called on invalid entity %u",
                      static_cast<uint32_t>(entt::to_integral(entity)));
        return;
    }

    // 1) Unlink the subtree root from its parent and sibling chain FIRST so
    //    no surviving parent or sibling retains a dangling entity reference.
    hierarchy::unlink_from_parent(registry_, entity);

    // 2) Collect the subtree before destroying components so we emit one
    //    META_CMD_DESTROY per host-instantiated renderable.
    destroy_scratch_.clear();
    hierarchy::collect_subtree(registry_, entity, destroy_scratch_);

    uint32_t destroyed_commands = 0u;
    for (const entt::entity e : destroy_scratch_) {
        if (const auto* rh = registry_.try_get<RenderHandle>(e); rh != nullptr && rh->value != 0u) {
            MetaCommand cmd{};
            cmd.type = static_cast<uint32_t>(META_CMD_DESTROY);
            cmd.handle_id = rh->value;
            snapshots_.push_command(cmd);
            ++destroyed_commands;
        }
    }
    if (destroyed_commands > 0u) {
        stats_.commands_emitted.fetch_add(destroyed_commands, std::memory_order_relaxed);
    }

    // 3) Destroy all entities in the subtree (EnTT automatically removes
    //    RootTag and all components in O(1) per entity).
    uint32_t destroyed = 0u;
    for (const entt::entity e : destroy_scratch_) {
        if (registry_.valid(e)) {
            registry_.destroy(e);
            ++destroyed;
        }
    }
    stats_.entities_destroyed.fetch_add(destroyed, std::memory_order_relaxed);
}

void MetaEngine::set_local_transform(entt::entity entity, const math::TRS& trs) {
    if (!registry_.valid(entity) || !registry_.all_of<LocalTransform>(entity)) {
        META_LOG_WARN("set_local_transform on invalid/transform-less entity %u",
                      static_cast<uint32_t>(entt::to_integral(entity)));
        return;
    }
    registry_.get<LocalTransform>(entity).trs = trs;
    if (auto* handle = registry_.try_get<PhysicsBodyHandle>(entity)) {
        if (const auto* rb = registry_.try_get<const RigidBody>(entity);
            rb != nullptr && rb->motion_type != BodyMotionType::Kinematic) {
            handle->needs_teleport = true;
            registry_.emplace_or_replace<TeleportPendingTag>(entity);
        }
    }
}

MetaResult MetaEngine::push_input(const MetaInputEvent* events, uint32_t count) noexcept {
    if (count == 0u) {
        return META_OK;
    }
    if (events == nullptr) {
        META_LOG_WARN("push_input: null event array with count=%u ignored", count);
        return META_ERR_INVALID_ARGUMENT;
    }
    const uint32_t staged = input_queue_.try_push_batch(events, count);
    stats_.inputs_received.fetch_add(staged, std::memory_order_relaxed);
    const uint32_t dropped = count - staged;
    if (dropped > 0u) {
        stats_.inputs_dropped.fetch_add(dropped, std::memory_order_relaxed);
        return META_ERR_QUEUE_FULL;
    }
    return META_OK;
}

MetaResult MetaEngine::push_poses(const MetaPoseEvent* poses, uint32_t count) noexcept {
    if (count == 0u) {
        return META_OK;
    }
    if (poses == nullptr) {
        META_LOG_WARN("push_poses: null pose array with count=%u ignored", count);
        return META_ERR_INVALID_ARGUMENT;
    }
    const uint32_t staged = pose_queue_.try_push_batch(poses, count);
    stats_.poses_received.fetch_add(staged, std::memory_order_relaxed);
    const uint32_t dropped = count - staged;
    if (dropped > 0u) {
        stats_.poses_dropped.fetch_add(dropped, std::memory_order_relaxed);
        return META_ERR_QUEUE_FULL;
    }
    return META_OK;
}

MetaResult MetaEngine::step(float delta_time) {
    if (sim_worker_.is_running()) {
        META_LOG_WARN("step: ignored while dedicated simulation worker thread is active");
        return META_ERR_INVALID_ARGUMENT;
    }
    return step_internal_(delta_time);
}

void MetaEngine::run_fixed_physics_step_(float fixed_dt) {
    // 1) Snapshot previous fixed-step transforms BEFORE advancing physics so
    //    high-refresh hosts (120/144/240 Hz) interpolate Prev -> World by alpha.
    hierarchy::snapshot_previous_transforms(registry_, traversal_scratch_);

    // 2) Optional deterministic fixed-rate gameplay/physics logic (C++ callback
    //    and/or fixed-step WASM systems). Either can write any transform, so
    //    everything is propagated after them.
    const bool has_callback = static_cast<bool>(fixed_step_callback_);
    const bool has_fixed_wasm = wasm_runtime_ != nullptr && wasm_runtime_->has_fixed_systems();
    const bool has_fixed_logic = has_callback || has_fixed_wasm;
    if (has_fixed_logic) {
        if (has_callback) {
            fixed_step_callback_(*this, fixed_dt);
        }
        if (has_fixed_wasm) {
            wasm_runtime_->execute_fixed_systems(*this, fixed_dt, frame_counter_, fixed_events_,
                                                 fixed_poses_);
            fixed_events_.clear();
            fixed_poses_.clear();
        }
        hierarchy::commit_fixed_step_locals(registry_);
        hierarchy::update_world_transforms(registry_, traversal_scratch_);
        if (!registry_.storage<RigidBody>().empty()) {
            ensure_physics_world_(); // fixed logic may have added the first body
        }
    }

    // 3) Two-way internal sync: EnTT (Kinematic/Spawn/Teleport) -> Jolt ->
    //    Fixed Step -> EnTT (Dynamic Transforms) -> Hierarchy propagation.
    //    Without fixed logic only physics moves anything between ticks, so all
    //    passes are limited to what it moved.
    if (physics_world_) {
        if (has_fixed_logic) {
            sync_bodies_();
            physics_world_->apply_pose_changes(registry_, true);
            physics_world_->track_kinematic_motion(registry_, true);
        } else {
            physics_world_->apply_pose_changes(registry_, false);
        }
        // The accumulator still holds this tick's time.
        const double frame_alpha = std::min(1.0, fixed_dt_ / physics_accumulator_);
        physics_world_->sync_from_ecs(registry_, fixed_dt, static_cast<float>(frame_alpha));
        physics_world_->step(fixed_dt);
        physics_world_->sync_to_ecs(registry_);
        hierarchy::update_moved_body_subtrees(registry_, traversal_scratch_);
    }

    stats_.physics_steps.fetch_add(1u, std::memory_order_relaxed);
}

MetaResult MetaEngine::step_internal_(float delta_time) {
    const log::SinkContext log_context(log_sink_);
    if (!std::isfinite(delta_time) || delta_time < 0.0f) {
        META_LOG_WARN("step: rejected invalid delta_time=%f", static_cast<double>(delta_time));
        return META_ERR_INVALID_ARGUMENT;
    }
    if (delta_time > kMaxDeltaTimeSeconds) {
        delta_time = kMaxDeltaTimeSeconds;
    }

    ++frame_counter_;
    stats_.steps.fetch_add(1u, std::memory_order_relaxed);
    stats_.last_delta_time.store(delta_time, std::memory_order_relaxed);

    // 1) Drain staged input and 6DOF pose queues in one bulk pass each.
    //    Read the drop count BEFORE draining, so that everything staged ahead
    //    of an observed drop has been processed by the end of this step.
    const uint32_t input_drops = input_queue_.dropped();
    const uint32_t drained_in = input_queue_.drain_batch(drained_events_);
    if (drained_in > 0u) {
        stats_.inputs_processed.fetch_add(drained_in, std::memory_order_relaxed);
    }
    const uint32_t drained_p = pose_queue_.drain_batch(drained_poses_);
    if (drained_p > 0u) {
        stats_.poses_processed.fetch_add(drained_p, std::memory_order_relaxed);
    }

    // 2) Gameplay systems: Phase 1 demo systems + Phase 3 batched WASM systems.
    demo::update_wave_system(registry_, demo_state_, delta_time, drained_events_);
    demo::update_orbit_system(registry_, delta_time);
    if (wasm_runtime_ != nullptr && wasm_runtime_->has_variable_systems()) {
        wasm_runtime_->execute_variable_systems(*this, delta_time, frame_counter_, drained_events_,
                                                drained_poses_);
    }
    if (input_drops != seen_input_drops_) {
        // A dropped RELEASE would leave its key held forever. Release all
        // keys AFTER the batch, so a queued PRESS cannot set them again.
        META_LOG_WARN("input queue overflow: %u events dropped, releasing held keys",
                      input_drops - seen_input_drops_);
        demo_state_.held_mask = 0u;
        seen_input_drops_ = input_drops;
    }

    // 3) Hierarchy propagation: local -> world transforms (gives newly spawned
    //    bodies and kinematic drivers their up-to-date WorldTransform).
    hierarchy::update_world_transforms(registry_, traversal_scratch_);
    // Writes made between fixed ticks take effect at once (never interpolated).
    hierarchy::snap_externally_changed_locals(registry_);

    // 4) Fixed-timestep physics accumulator (60 Hz default).
    //    Only initializes Jolt lazily once a RigidBody exists (or enable_physics
    //    was explicitly called), keeping pure non-physics scenes zero-cost.
    const bool has_rigid_bodies = !registry_.storage<RigidBody>().empty();
    const bool has_fixed_wasm = wasm_runtime_ != nullptr && wasm_runtime_->has_fixed_systems();
    if (has_fixed_wasm) {
        append_capped(fixed_events_, drained_events_, InputQueue::kCapacity);
        append_capped(fixed_poses_, drained_poses_, PoseQueue::kCapacity);
    } else {
        fixed_events_.clear();
        fixed_poses_.clear();
    }
    if (physics_world_ != nullptr || has_rigid_bodies || fixed_step_callback_ || has_fixed_wasm) {
        if (has_rigid_bodies) {
            ensure_physics_world_();
        }
        if (physics_world_) {
            sync_bodies_();
            // Applied now so a teleport is visible even without a fixed tick.
            physics_world_->apply_pose_changes(registry_, true);
            physics_world_->track_kinematic_motion(registry_, false);
        }

        physics_accumulator_ += static_cast<double>(delta_time);
        const double max_accum = fixed_dt_ * static_cast<double>(max_physics_substeps_);
        if (physics_accumulator_ > max_accum) {
            physics_accumulator_ = max_accum;
        }

        uint32_t substeps = 0u;
        while (physics_accumulator_ >= fixed_dt_ && substeps < max_physics_substeps_) {
            run_fixed_physics_step_(static_cast<float>(fixed_dt_));
            physics_accumulator_ -= fixed_dt_;
            ++substeps;
        }
        if (substeps == max_physics_substeps_ && physics_accumulator_ >= fixed_dt_) {
            physics_accumulator_ = 0.0;
        }
        interpolation_alpha_ =
            static_cast<float>(std::clamp(physics_accumulator_ / fixed_dt_, 0.0, 1.0));
    } else {
        interpolation_alpha_ = 1.0f;
    }

    // 5) Flatten visible renderables into asset-grouped contiguous batches on
    //    the simulation-owned write buffer (never races with host reads).
    if (interpolation_enabled_) {
        hierarchy::build_render_poses(registry_, interpolation_alpha_, traversal_scratch_);
    } else {
        registry_.clear<RenderPose>();
    }
    SnapshotManager::FrameBuffer& buffer = snapshots_.begin_write();
    flatten_renderables_(buffer);

    // 6) Commit write buffer into the triple-buffer mailbox and publish any
    //    staged durable lifecycle/asset/haptic commands.
    snapshots_.commit_write(frame_counter_);
    return META_OK;
}

void MetaEngine::flatten_renderables_(SnapshotManager::FrameBuffer& buffer) {
    // Pass 0 (cold path): assign stable RenderHandles only to newly created
    // renderables that do not have one yet, avoiding a per-entity branch in
    // the hot transform flattening loop.
    uint32_t instantiated = 0u;
    auto uninitialized = registry_.view<const Renderable>(entt::exclude<RenderHandle>);
    for (const entt::entity e : uninitialized) {
        const uint32_t handle = allocate_render_handle_();
        registry_.emplace<RenderHandle>(e, handle);
        MetaCommand cmd{};
        cmd.type = static_cast<uint32_t>(META_CMD_INSTANTIATE);
        cmd.handle_id = handle;
        cmd.secondary_id = uninitialized.get<const Renderable>(e).asset_id;
        try {
            snapshots_.push_command(cmd);
        } catch (...) {
            // Otherwise the entity would be drawn under a handle the host was
            // never told about. Without the component the next step retries.
            registry_.remove<RenderHandle>(e);
            throw;
        }
        ++instantiated;
    }
    if (instantiated > 0u) {
        stats_.commands_emitted.fetch_add(instantiated, std::memory_order_relaxed);
    }

    // Pass 1 (hot path): read all visible renderables once, build flattened
    // 64-byte MetaRenderTransform records, and tally per-(asset_id, shadows)
    // batch buckets. batch_lookup_ and batch_buckets_ stay warm across frames
    // so steady-state steps perform zero heap allocations.
    flatten_scratch_.clear();
    flatten_bucket_indices_.clear();
    active_buckets_.clear();
    for (BatchBucket& bucket : batch_buckets_) {
        bucket.count = 0u;
    }

    auto view = registry_.view<const WorldTransform, const Renderable, const RenderHandle>();
    const size_t hint = view.size_hint();
    flatten_scratch_.reserve(hint);
    flatten_bucket_indices_.reserve(hint);

    const bool has_render_poses = !registry_.storage<RenderPose>().empty();

    for (const entt::entity e : view) {
        const auto& renderable = view.get<const Renderable>(e);
        if ((renderable.flags & render_flags::kVisible) == 0u) {
            continue;
        }
        math::TRS world = view.get<const WorldTransform>(e).trs;
        if (has_render_poses) {
            if (const auto* pose = registry_.try_get<const RenderPose>(e)) {
                world = pose->trs;
            }
        }
        const uint32_t handle = view.get<const RenderHandle>(e).value;

        const uint32_t shadow_bit = (renderable.flags & render_flags::kCastShadows) != 0u ? 1u : 0u;
        const uint64_t batch_key = (static_cast<uint64_t>(renderable.asset_id) << 1u) | shadow_bit;

        uint32_t bucket_idx = 0u;
        const auto it = batch_lookup_.find(batch_key);
        if (it == batch_lookup_.end()) {
            // Bucket before lookup entry: if either allocation throws, the
            // lookup never holds an index past the end of batch_buckets_.
            bucket_idx = static_cast<uint32_t>(batch_buckets_.size());
            batch_buckets_.push_back(BatchBucket{
                batch_key,
                renderable.asset_id,
                renderable.flags & render_flags::kCastShadows,
                0u,
                0u,
            });
            batch_lookup_.emplace(batch_key, bucket_idx);
        } else {
            bucket_idx = it->second;
        }
        if (batch_buckets_[bucket_idx].count == 0u) {
            active_buckets_.push_back(bucket_idx);
        }
        ++batch_buckets_[bucket_idx].count;

        MetaRenderTransform& out = flatten_scratch_.emplace_back();
        out.px = world.position.x;
        out.py = world.position.y;
        out.pz = world.position.z;
        out.qx = world.rotation.x;
        out.qy = world.rotation.y;
        out.qz = world.rotation.z;
        out.qw = world.rotation.w;
        out.sx = world.scale.x;
        out.sy = world.scale.y;
        out.sz = world.scale.z;
        out.asset_id = renderable.asset_id;
        out.flags = renderable.flags;
        out.render_handle = handle;
        out.bone_offset = 0u;
        out.bone_count = 0u;
        out.reserved0 = 0u;

        flatten_bucket_indices_.push_back(bucket_idx);
    }

    const size_t total = flatten_scratch_.size();
    if (total == 0u) {
        return;
    }

    // Fast path: single active batch requires zero scatter copy.
    if (active_buckets_.size() == 1u) {
        const BatchBucket& only = batch_buckets_[active_buckets_[0]];
        buffer.transforms.swap(flatten_scratch_);
        buffer.batches.push_back(MetaRenderBatch{
            only.asset_id,
            0u,
            static_cast<uint32_t>(total),
            only.flags,
        });
        return;
    }

    // Deterministic batch order sorted by (asset_id, shadow_bit).
    std::sort(active_buckets_.begin(), active_buckets_.end(), [this](uint32_t a, uint32_t b) {
        return batch_buckets_[a].key < batch_buckets_[b].key;
    });

    uint32_t offset = 0u;
    buffer.batches.reserve(active_buckets_.size());
    for (const uint32_t b : active_buckets_) {
        BatchBucket& bucket = batch_buckets_[b];
        bucket.cursor = offset;
        buffer.batches.push_back(MetaRenderBatch{
            bucket.asset_id,
            offset,
            bucket.count,
            bucket.flags,
        });
        offset += bucket.count;
    }

    // Scatter into contiguous batch slices.
    buffer.transforms.resize(total);
    for (size_t i = 0; i < total; ++i) {
        const uint32_t dest = batch_buckets_[flatten_bucket_indices_[i]].cursor++;
        buffer.transforms[dest] = flatten_scratch_[i];
    }
}

MetaResult MetaEngine::swap_and_poll(MetaFrameSnapshot* out) {
    if (out == nullptr) {
        META_LOG_WARN("swap_and_poll: null out_snapshot pointer; no poll performed");
        return META_ERR_INVALID_ARGUMENT;
    }
    snapshots_.poll(out);
    stats_.frames_published.fetch_add(1u, std::memory_order_relaxed);
    return META_OK;
}

EngineStatsSnapshot MetaEngine::stats() const noexcept {
    EngineStatsSnapshot s{};
    s.steps = stats_.steps.load(std::memory_order_relaxed);
    s.physics_steps = stats_.physics_steps.load(std::memory_order_relaxed);
    s.frames_published = stats_.frames_published.load(std::memory_order_relaxed);
    s.inputs_received = stats_.inputs_received.load(std::memory_order_relaxed);
    s.inputs_dropped = stats_.inputs_dropped.load(std::memory_order_relaxed);
    s.inputs_processed = stats_.inputs_processed.load(std::memory_order_relaxed);
    s.poses_received = stats_.poses_received.load(std::memory_order_relaxed);
    s.poses_dropped = stats_.poses_dropped.load(std::memory_order_relaxed);
    s.poses_processed = stats_.poses_processed.load(std::memory_order_relaxed);
    s.entities_created = stats_.entities_created.load(std::memory_order_relaxed);
    s.entities_destroyed = stats_.entities_destroyed.load(std::memory_order_relaxed);
    s.commands_emitted = stats_.commands_emitted.load(std::memory_order_relaxed);
    s.last_delta_time = stats_.last_delta_time.load(std::memory_order_relaxed);
    return s;
}

} // namespace meta
