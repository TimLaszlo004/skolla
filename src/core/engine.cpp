/**
 * @file engine.cpp
 * @brief SkollaEngine implementation: per-frame simulation pipeline.
 */

#include "core/engine.h"

#include <algorithm>
#include <cmath>

#include "core/log.h"
#include "core/scene_loader.h"
#include "ecs/hierarchy.h"

namespace skolla {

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

SkollaEngine::SkollaEngine(const SkollaEngineConfig& config)
    : log_sink_(config.log_callback, config.log_user_data),
      project_root_(config.project_root_path != nullptr ? config.project_root_path : ""),
      compiled_mode_(config.is_compiled_mode != 0u) {
    const log::SinkContext log_context(log_sink_);
    registry_.on_destroy<PhysicsBodyHandle>()
        .connect<&SkollaEngine::on_destroy_physics_handle_>(this);
    registry_.on_destroy<SkinnedMesh>()
        .connect<&SkollaEngine::on_destroy_skinned_mesh_>(this);
    registry_.on_construct<RigidBody>().connect<&mark_spawn_pending>();
    registry_.on_update<RigidBody>().connect<&mark_spawn_pending>();
    registry_.on_construct<CompoundPart>().connect<&mark_compound_dirty>();
    registry_.on_destroy<CompoundPart>().connect<&mark_compound_dirty>();
    // Exists up front: signals must not create storages during destroy().
    (void)registry_.storage<CompoundRebuildTag>();

    if (project_root_.empty()) {
        SKOLLA_LOG_WARN("engine created without a project root; "
                      "content-driven features (wasm/hierarchy/UI files) will be unavailable");
    } else {
        try_load_project_scene_();
    }

    if ((config.flags & static_cast<uint32_t>(SKOLLA_CONFIG_ASYNC_SIM_THREAD)) != 0u) {
        (void)start_sim_worker(1.0 / fixed_dt_);
    }
}

SkollaEngine::~SkollaEngine() {
    teardown_log_context_.emplace(log_sink_);
    // Stop the simulation worker FIRST so no concurrent step() touches the
    // ECS registry, PhysicsWorld, AnimationSystem, UiSystem, or SnapshotManager.
    sim_worker_.stop();
    if (ui_system_) {
        // Suppress texture release commands during full engine teardown.
        ui_system_->set_host_callbacks({});
        ui_system_.reset();
    }
}

void SkollaEngine::on_destroy_physics_handle_(entt::registry& reg, entt::entity e) noexcept {
    if (physics_world_) {
        const auto& handle = reg.get<PhysicsBodyHandle>(e);
        physics_world_->destroy_body(handle.body_id);
    }
}

void SkollaEngine::on_destroy_skinned_mesh_(entt::registry& /*reg*/, entt::entity e) noexcept {
    if (animation_system_) {
        animation_system_->on_entity_destroyed(e);
    }
}

void SkollaEngine::ensure_physics_world_() {
    if (!physics_world_) {
        physics_world_ = std::make_unique<physics::PhysicsWorld>(physics_config_);
    }
}

void SkollaEngine::ensure_wasm_runtime_() {
    if (!wasm_runtime_) {
        wasm_runtime_ = std::make_unique<wasm::WasmRuntime>(compiled_mode_);
    }
}

void SkollaEngine::ensure_animation_system_() {
    if (!animation_system_) {
        animation_system_ = std::make_unique<animation::AnimationSystem>();
    }
}

void SkollaEngine::wire_ui_host_callbacks_() {
    if (!ui_system_) {
        return;
    }
    ui::UiHostCallbacks callbacks;
    callbacks.register_asset = [this](uint32_t asset_id, std::string_view uri) {
        register_asset(asset_id, uri);
    };
    callbacks.unregister_asset = [this](uint32_t asset_id) { unregister_asset(asset_id); };
    callbacks.create_texture = [this](uint32_t id, uint32_t width, uint32_t height,
                                      const uint8_t* rgba) {
        snapshots_.push_create_texture(id, width, height, rgba);
        stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
    };
    callbacks.release_texture = [this](uint32_t id) {
        SkollaCommand cmd{};
        cmd.type = static_cast<uint32_t>(SKOLLA_CMD_RELEASE_TEXTURE);
        cmd.handle_id = id;
        snapshots_.push_command(cmd);
        stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
    };
    ui_system_->set_host_callbacks(std::move(callbacks));
}

std::unique_ptr<ui::UiSystem> SkollaEngine::make_ui_system(int32_t width, int32_t height,
                                                         float dp_ratio) const {
    apply_host_viewport_(width, height, dp_ratio);
    auto ui = std::make_unique<ui::UiSystem>(width, height, dp_ratio);
    ui->set_base_directory(project_root_);
    return ui;
}

void SkollaEngine::apply_host_viewport_(int32_t& width, int32_t& height,
                                      float& dp_ratio) const noexcept {
    if (host_viewport_) {
        width = host_viewport_->width;
        height = host_viewport_->height;
        if (host_viewport_->dp_ratio > 0.0f) {
            dp_ratio = host_viewport_->dp_ratio;
        }
    }
}

void SkollaEngine::ensure_ui_system_() {
    if (!ui_system_) {
        install_ui_system(make_ui_system(1280, 720, 1.0f));
    }
}

void SkollaEngine::announce_ui_changes_() {
    int32_t width = 0;
    int32_t height = 0;
    float dp_ratio = 1.0f;
    ui_system_->get_viewport(width, height, dp_ratio);
    const auto w = static_cast<uint32_t>(width);
    const auto h = static_cast<uint32_t>(height);
    const auto dp = static_cast<uint32_t>(std::lround(dp_ratio * 1000.0f));
    if (w != announced_ui_width_ || h != announced_ui_height_ || dp != announced_ui_dp_milli_) {
        SkollaCommand cmd{};
        cmd.type = static_cast<uint32_t>(SKOLLA_CMD_UI_VIEWPORT);
        cmd.handle_id = w;
        cmd.secondary_id = h;
        cmd.payload = dp;
        snapshots_.push_command(cmd);
        stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
        announced_ui_width_ = w;
        announced_ui_height_ = h;
        announced_ui_dp_milli_ = dp;
    }
    const uint32_t state = ui_system_->input_state();
    if (state != announced_ui_state_) {
        SkollaCommand cmd{};
        cmd.type = static_cast<uint32_t>(SKOLLA_CMD_UI_STATE);
        cmd.handle_id = state;
        snapshots_.push_command(cmd);
        stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
        announced_ui_state_ = state;
    }
}

void SkollaEngine::apply_viewport_events_() {
    // Remembered even without a UI, for one created or loaded later.
    for (const SkollaInputEvent& ev : drained_events_) {
        if (ev.device_type != SKOLLA_INPUT_VIEWPORT || !(ev.analog_x >= 1.0f) ||
            !(ev.analog_x <= 65535.0f) || !(ev.analog_y >= 1.0f) || !(ev.analog_y <= 65535.0f)) {
            continue;
        }
        float dp_ratio = host_viewport_ ? host_viewport_->dp_ratio : 0.0f; // 0: unspecified
        if (ev.code != 0u) {
            dp_ratio = static_cast<float>(ev.code) / 1000.0f;
        }
        host_viewport_ = HostViewport{static_cast<int32_t>(std::lround(ev.analog_x)),
                                      static_cast<int32_t>(std::lround(ev.analog_y)), dp_ratio};
    }
}

bool SkollaEngine::load_wasm_system_bytes(const uint8_t* data, size_t size,
                                        const wasm::WasmSystemConfig& config) {
    const log::SinkContext log_context(log_sink_);
    ensure_wasm_runtime_();
    return wasm_runtime_->load_system_bytes(data, size, config);
}

bool SkollaEngine::load_wasm_system_file(const std::string& path,
                                       const wasm::WasmSystemConfig& config) {
    const log::SinkContext log_context(log_sink_);
    ensure_wasm_runtime_();
    return wasm_runtime_->load_system_file(path, config);
}

bool SkollaEngine::unload_wasm_system(std::string_view name) {
    const log::SinkContext log_context(log_sink_);
    if (!wasm_runtime_) {
        return false;
    }
    return wasm_runtime_->unload_system(name);
}

bool SkollaEngine::load_wasm_schedule(const std::string& baked_graph_path) {
    const log::SinkContext log_context(log_sink_);
    if (!wasm_runtime_) {
        return true;
    }
    return wasm_runtime_->rebuild_schedule(baked_graph_path);
}

bool SkollaEngine::merge_wasm_runtime(std::unique_ptr<wasm::WasmRuntime> staged,
                                    const std::string& baked_graph_path) {
    const log::SinkContext log_context(log_sink_);
    if (!has_wasm_systems()) {
        wasm_runtime_ = std::move(staged); // scheduled by the caller
        return true;
    }
    return !staged || wasm_runtime_->adopt(*staged, baked_graph_path);
}

wasm::ExecutionSchedule SkollaEngine::wasm_schedule(bool fixed_step) const {
    if (!wasm_runtime_) {
        return {};
    }
    return wasm_runtime_->active_schedule(fixed_step);
}

std::vector<wasm::SystemNodeMetadata> SkollaEngine::wasm_stage_metadata(bool fixed_step) const {
    if (!wasm_runtime_) {
        return {};
    }
    return wasm_runtime_->stage_metadata(fixed_step);
}

wasm::WasmRuntimeStats SkollaEngine::wasm_stats() const noexcept {
    if (!wasm_runtime_) {
        return {};
    }
    return wasm_runtime_->stats();
}

// ---- Phase 4: Skeletal Animation (ozz-animation) ----

uint32_t SkollaEngine::load_skeleton_file(const std::string& path) {
    const log::SinkContext log_context(log_sink_);
    ensure_animation_system_();
    return animation_system_->load_skeleton_file(path);
}

uint32_t SkollaEngine::load_skeleton_memory(const uint8_t* data, size_t size) {
    const log::SinkContext log_context(log_sink_);
    ensure_animation_system_();
    return animation_system_->load_skeleton_memory(data, size);
}

uint32_t SkollaEngine::create_skeleton(const animation::SkeletonDesc& desc) {
    const log::SinkContext log_context(log_sink_);
    ensure_animation_system_();
    return animation_system_->create_skeleton(desc);
}

bool SkollaEngine::save_skeleton_file(uint32_t skeleton_id, const std::string& path) const {
    const log::SinkContext log_context(log_sink_);
    if (!animation_system_) {
        return false;
    }
    return animation_system_->save_skeleton_file(skeleton_id, path);
}

bool SkollaEngine::set_skeleton_bone_order(uint32_t skeleton_id,
                                         const std::vector<std::string>& joint_names) {
    const log::SinkContext log_context(log_sink_);
    if (!animation_system_) {
        return false;
    }
    return animation_system_->set_bone_order(skeleton_id, joint_names);
}

bool SkollaEngine::set_skeleton_inverse_bind_matrices(uint32_t skeleton_id,
                                                    const SkollaBoneMatrix* matrices,
                                                    uint32_t count) {
    const log::SinkContext log_context(log_sink_);
    if (!animation_system_) {
        return false;
    }
    return animation_system_->set_inverse_bind_matrices(skeleton_id, matrices, count);
}

bool SkollaEngine::unload_skeleton(uint32_t skeleton_id) {
    const log::SinkContext log_context(log_sink_);
    if (!animation_system_) {
        return false;
    }
    return animation_system_->unload_skeleton(skeleton_id);
}

uint32_t SkollaEngine::load_animation_file(const std::string& path) {
    const log::SinkContext log_context(log_sink_);
    ensure_animation_system_();
    return animation_system_->load_animation_file(path);
}

uint32_t SkollaEngine::load_animation_memory(const uint8_t* data, size_t size) {
    const log::SinkContext log_context(log_sink_);
    ensure_animation_system_();
    return animation_system_->load_animation_memory(data, size);
}

uint32_t SkollaEngine::create_animation(const animation::AnimationClipDesc& desc) {
    const log::SinkContext log_context(log_sink_);
    ensure_animation_system_();
    return animation_system_->create_animation(desc);
}

bool SkollaEngine::save_animation_file(uint32_t clip_id, const std::string& path) const {
    const log::SinkContext log_context(log_sink_);
    if (!animation_system_) {
        return false;
    }
    return animation_system_->save_animation_file(clip_id, path);
}

bool SkollaEngine::unload_animation(uint32_t clip_id) {
    const log::SinkContext log_context(log_sink_);
    if (!animation_system_) {
        return false;
    }
    return animation_system_->unload_animation(clip_id);
}

bool SkollaEngine::attach_skinned_mesh(entt::entity entity, const SkinnedMesh& skinned) {
    const log::SinkContext log_context(log_sink_);
    if (!registry_.valid(entity) || !registry_.all_of<Renderable>(entity)) {
        SKOLLA_LOG_WARN("attach_skinned_mesh: invalid or non-renderable entity %u",
                      static_cast<uint32_t>(entt::to_integral(entity)));
        return false;
    }
    ensure_animation_system_();
    registry_.emplace_or_replace<SkinnedMesh>(entity, skinned);
    return true;
}

void SkollaEngine::merge_animation_system(std::unique_ptr<animation::AnimationSystem> staged) {
    if (!animation_system_) {
        animation_system_ = std::move(staged);
    } else if (staged) {
        animation_system_->absorb(std::move(*staged));
    }
}

uint32_t SkollaEngine::skeleton_joint_count(uint32_t skeleton_id) const noexcept {
    if (!animation_system_) {
        return 0u;
    }
    return animation_system_->skeleton_joint_count(skeleton_id);
}

uint32_t SkollaEngine::skeleton_bone_count(uint32_t skeleton_id) const noexcept {
    if (!animation_system_) {
        return 0u;
    }
    return animation_system_->skeleton_bone_count(skeleton_id);
}

float SkollaEngine::animation_duration(uint32_t clip_id) const noexcept {
    if (!animation_system_) {
        return 0.0f;
    }
    return animation_system_->animation_duration(clip_id);
}

animation::AnimationStats SkollaEngine::animation_stats() const noexcept {
    if (!animation_system_) {
        return {};
    }
    return animation_system_->stats();
}

// ---- Phase 4: UI Layout & Rendering (RmlUi) ----

void SkollaEngine::enable_ui(int32_t width, int32_t height, float dp_ratio) {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        install_ui_system(make_ui_system(width, height, dp_ratio));
    } else {
        set_ui_viewport(width, height, dp_ratio);
    }
}

void SkollaEngine::set_ui_viewport(int32_t width, int32_t height, float dp_ratio) {
    const log::SinkContext log_context(log_sink_);
    ensure_ui_system_();
    apply_host_viewport_(width, height, dp_ratio);
    ui_system_->set_viewport(width, height, dp_ratio);
}

void SkollaEngine::register_ui_texture_metadata(const std::string& uri, uint32_t asset_id,
                                              int32_t width, int32_t height) {
    const log::SinkContext log_context(log_sink_);
    ensure_ui_system_();
    ui_system_->register_texture_metadata(uri, asset_id, width, height);
}

bool SkollaEngine::load_ui_font_face(const std::string& path, bool fallback) {
    const log::SinkContext log_context(log_sink_);
    ensure_ui_system_();
    return ui_system_->load_font_face(path, fallback);
}

bool SkollaEngine::load_ui_document_file(const std::string& path, bool show) {
    const log::SinkContext log_context(log_sink_);
    ensure_ui_system_();
    return ui_system_->load_document_file(path, show);
}

bool SkollaEngine::load_ui_document_rml(const std::string& rml, const std::string& source_url,
                                      bool show) {
    const log::SinkContext log_context(log_sink_);
    ensure_ui_system_();
    return ui_system_->load_document_rml(rml, source_url, show);
}

void SkollaEngine::unload_all_ui_documents() {
    const log::SinkContext log_context(log_sink_);
    if (ui_system_) {
        ui_system_->unload_all_documents();
    }
}

bool SkollaEngine::set_ui_element_text(const std::string& element_id,
                                     const std::string& rml_or_text) {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return false;
    }
    return ui_system_->set_element_text(element_id, rml_or_text);
}

std::string SkollaEngine::get_ui_element_text(const std::string& element_id) const {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return {};
    }
    return ui_system_->get_element_text(element_id);
}

std::string SkollaEngine::get_ui_input_value(const std::string& element_id) const {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return {};
    }
    return ui_system_->get_input_value(element_id);
}

bool SkollaEngine::set_ui_input_value(const std::string& element_id, const std::string& value) {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return false;
    }
    return ui_system_->set_input_value(element_id, value);
}

bool SkollaEngine::set_ui_element_property(const std::string& element_id,
                                         const std::string& property,
                                         const std::string& value) {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return false;
    }
    return ui_system_->set_element_property(element_id, property, value);
}

bool SkollaEngine::set_ui_element_class(const std::string& element_id,
                                      const std::string& class_name, bool active) {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return false;
    }
    return ui_system_->set_element_class(element_id, class_name, active);
}

bool SkollaEngine::focus_ui_element(const std::string& element_id) {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return false;
    }
    return ui_system_->focus_element(element_id);
}

void SkollaEngine::blur_ui_focus() {
    const log::SinkContext log_context(log_sink_);
    if (ui_system_) {
        ui_system_->blur_focus();
    }
}

bool SkollaEngine::get_ui_element_scroll(const std::string& element_id,
                                       float& out_scroll_left, float& out_scroll_top) const {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return false;
    }
    return ui_system_->get_element_scroll(element_id, out_scroll_left, out_scroll_top);
}

void SkollaEngine::set_ui_event_callback(ui::UiEventCallback cb) {
    const log::SinkContext log_context(log_sink_);
    ensure_ui_system_();
    ui_system_->set_event_callback(std::move(cb));
}

bool SkollaEngine::bind_ui_event(const std::string& element_id, const std::string& event_type) {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return false;
    }
    return ui_system_->bind_event(element_id, event_type);
}

bool SkollaEngine::get_ui_generated_texture(uint32_t texture_id, ui::UiTextureData& out) const {
    const log::SinkContext log_context(log_sink_);
    if (!ui_system_) {
        return false;
    }
    return ui_system_->get_generated_texture(texture_id, out);
}

void SkollaEngine::install_ui_system(std::unique_ptr<ui::UiSystem> ui) {
    ui_system_ = std::move(ui);
    wire_ui_host_callbacks_();
}

ui::UiStats SkollaEngine::ui_stats() const noexcept {
    if (!ui_system_) {
        return {};
    }
    return ui_system_->stats();
}

void SkollaEngine::enable_physics(const physics::PhysicsWorldConfig& config) {
    physics_config_ = config;
    if (!physics_world_) {
        physics_world_ = std::make_unique<physics::PhysicsWorld>(physics_config_);
    } else {
        physics_world_->set_gravity(config.gravity);
    }
}

void SkollaEngine::set_physics_limits(uint32_t max_bodies, uint32_t max_body_pairs,
                                    uint32_t max_contact_constraints) {
    if (physics_world_) {
        SKOLLA_LOG_WARN("set_physics_limits: ignored, the PhysicsWorld already exists");
        return;
    }
    physics_config_.max_bodies = max_bodies;
    physics_config_.max_body_pairs = max_body_pairs;
    physics_config_.max_contact_constraints = max_contact_constraints;
}

void SkollaEngine::sync_bodies_() {
    if (composition_dirty_) {
        physics_world_->refresh_composition(registry_);
        composition_dirty_ = false;
    }
    physics_world_->sync_spawns(registry_);
    physics_world_->update_compounds(registry_, true);
}

void SkollaEngine::mark_composition_dirty_(entt::entity entity) {
    // A childless entity without a body cannot change who belongs to whom.
    if (registry_.valid(entity) &&
        (registry_.all_of<RigidBody>(entity) || hierarchy::has_children(registry_, entity))) {
        composition_dirty_ = true;
    }
}

bool SkollaEngine::add_rigid_body(entt::entity entity, const RigidBody& body,
                                const Collider& collider) {
    if (!registry_.valid(entity) || !registry_.all_of<LocalTransform, WorldTransform>(entity)) {
        SKOLLA_LOG_WARN("add_rigid_body: invalid or transform-less entity %u",
                      static_cast<uint32_t>(entt::to_integral(entity)));
        return false;
    }
    if (!std::isfinite(body.mass) || !math::is_finite(body.linear_velocity) ||
        !math::is_finite(body.angular_velocity) || !math::is_finite(collider.half_extents)) {
        SKOLLA_LOG_WARN("add_rigid_body: non-finite parameters for entity %u",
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

void SkollaEngine::spawn_body_now_(entt::entity entity) {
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

void SkollaEngine::apply_impulse(entt::entity entity, const math::Vec3& impulse) {
    if (!registry_.valid(entity) || !registry_.all_of<RigidBody, Collider>(entity)) {
        return;
    }
    if (!math::is_finite(impulse)) {
        SKOLLA_LOG_WARN("apply_impulse: rejected non-finite impulse");
        return;
    }
    ensure_physics_world_();
    spawn_body_now_(entity);
    if (const auto* handle = registry_.try_get<PhysicsBodyHandle>(entity)) {
        physics_world_->apply_impulse(handle->body_id, impulse);
    }
}

void SkollaEngine::apply_force(entt::entity entity, const math::Vec3& force) {
    if (!registry_.valid(entity) || !registry_.all_of<RigidBody, Collider>(entity)) {
        return;
    }
    if (!math::is_finite(force)) {
        SKOLLA_LOG_WARN("apply_force: rejected non-finite force");
        return;
    }
    ensure_physics_world_();
    spawn_body_now_(entity);
    if (const auto* handle = registry_.try_get<PhysicsBodyHandle>(entity)) {
        physics_world_->apply_force(handle->body_id, force);
    }
}

void SkollaEngine::set_linear_velocity(entt::entity entity, const math::Vec3& velocity) {
    if (!registry_.valid(entity) || !registry_.all_of<RigidBody>(entity)) {
        return;
    }
    if (!math::is_finite(velocity)) {
        SKOLLA_LOG_WARN("set_linear_velocity: rejected non-finite velocity");
        return;
    }
    registry_.get<RigidBody>(entity).linear_velocity = velocity;
    if (physics_world_) {
        if (const auto* handle = registry_.try_get<PhysicsBodyHandle>(entity)) {
            physics_world_->set_linear_velocity(handle->body_id, velocity);
        }
    }
}

void SkollaEngine::set_angular_velocity(entt::entity entity, const math::Vec3& velocity) {
    if (!registry_.valid(entity) || !registry_.all_of<RigidBody>(entity)) {
        return;
    }
    if (!math::is_finite(velocity)) {
        SKOLLA_LOG_WARN("set_angular_velocity: rejected non-finite velocity");
        return;
    }
    registry_.get<RigidBody>(entity).angular_velocity = velocity;
    if (physics_world_) {
        if (const auto* handle = registry_.try_get<PhysicsBodyHandle>(entity)) {
            physics_world_->set_angular_velocity(handle->body_id, velocity);
        }
    }
}

void SkollaEngine::teleport_body(entt::entity entity, const math::TRS& world_trs) {
    if (!registry_.valid(entity) || !registry_.all_of<LocalTransform, WorldTransform>(entity)) {
        return;
    }
    if (!math::is_finite(world_trs)) {
        SKOLLA_LOG_WARN("teleport_body: rejected non-finite transform");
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

void SkollaEngine::set_gravity(const math::Vec3& gravity) {
    if (!math::is_finite(gravity)) {
        SKOLLA_LOG_WARN("set_gravity: rejected non-finite gravity");
        return;
    }
    physics_config_.gravity = gravity;
    if (physics_world_) {
        physics_world_->set_gravity(gravity);
    }
}

math::Vec3 SkollaEngine::gravity() const noexcept {
    if (physics_world_) {
        return physics_world_->gravity();
    }
    return physics_config_.gravity;
}

void SkollaEngine::set_fixed_timestep(double fixed_dt_seconds, uint32_t max_substeps) {
    if (!std::isfinite(fixed_dt_seconds) || fixed_dt_seconds <= 1e-5 || fixed_dt_seconds > 0.25) {
        SKOLLA_LOG_WARN("set_fixed_timestep: rejected invalid fixed_dt=%f", fixed_dt_seconds);
        return;
    }
    fixed_dt_ = fixed_dt_seconds;
    max_physics_substeps_ = std::max(1u, max_substeps);
}

physics::PhysicsStats SkollaEngine::physics_stats() const noexcept {
    if (!physics_world_) {
        return {};
    }
    return physics_world_->stats();
}

bool SkollaEngine::start_sim_worker(double target_hz) {
    return sim_worker_.start(
        [this](float dt) {
            const log::SinkContext log_context(log_sink_);
            try {
                (void)step_internal_(dt);
            } catch (const std::exception& e) { // logged here, while routed to this engine
                SKOLLA_LOG_ERROR("SimulationWorker: exception in step: %s", e.what());
            }
        },
        target_hz);
}

void SkollaEngine::stop_sim_worker() noexcept {
    sim_worker_.stop();
}

void SkollaEngine::try_load_project_scene_() {
    const std::string scene_path = project_root_ + "/skolla_scene.txt";
    const uint32_t created = scene::load_scene_file(*this, scene_path);
    if (created > 0u) {
        SKOLLA_LOG_INFO("project: loaded %u entities from %s", created, scene_path.c_str());
    }
}

uint32_t SkollaEngine::allocate_render_handle_() noexcept {
    uint32_t handle = next_render_handle_++;
    if (handle == 0u) {
        // Reserve 0 across 32-bit wrap-around.
        handle = next_render_handle_++;
    }
    return handle;
}

void SkollaEngine::register_asset(uint32_t asset_id, std::string_view uri) {
    snapshots_.push_register_asset(asset_id, uri);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

void SkollaEngine::unregister_asset(uint32_t asset_id) {
    SkollaCommand cmd{};
    cmd.type = static_cast<uint32_t>(SKOLLA_CMD_UNREGISTER_ASSET);
    cmd.handle_id = asset_id;
    snapshots_.push_command(cmd);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

void SkollaEngine::emit_haptic(uint32_t device_instance_id, SkollaHapticSlot slot,
                             float amplitude, uint32_t duration_ms) {
    float clamped = (std::isfinite(amplitude) && amplitude > 0.0f) ? amplitude : 0.0f;
    if (clamped > 1.0f) {
        clamped = 1.0f;
    }
    const uint32_t amp_u16 = static_cast<uint32_t>(std::lround(clamped * 65535.0f));
    SkollaCommand cmd{};
    cmd.type = static_cast<uint32_t>(SKOLLA_CMD_HAPTIC);
    cmd.handle_id = device_instance_id;
    cmd.secondary_id = (static_cast<uint32_t>(slot) << 16u) | (amp_u16 & 0xFFFFu);
    cmd.payload = duration_ms;
    snapshots_.push_command(cmd);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

void SkollaEngine::play_audio(uint32_t voice_id, uint32_t asset_id, SkollaAudioBus bus,
                            uint32_t play_flags, float volume, float pitch) {
    float vol = (std::isfinite(volume) && volume > 0.0f) ? volume : 0.0f;
    if (vol > 1.0f) {
        vol = 1.0f;
    }
    float pit = (std::isfinite(pitch) && pitch > 0.01f) ? pitch : 1.0f;
    if (pit > 2.55f) {
        pit = 2.55f;
    }
    const uint32_t bus_bits = static_cast<uint32_t>(bus) & 0xFu;
    const uint32_t flag_bits = play_flags & 0xFu;
    const uint32_t pitch_pct = static_cast<uint32_t>(std::lround(pit * 100.0f)) & 0xFFu;
    const uint32_t vol_u16 = static_cast<uint32_t>(std::lround(vol * 65535.0f)) & 0xFFFFu;

    SkollaCommand cmd{};
    cmd.type = static_cast<uint32_t>(SKOLLA_CMD_AUDIO_PLAY);
    cmd.handle_id = voice_id;
    cmd.secondary_id = asset_id;
    cmd.payload = (bus_bits << 28u) | (flag_bits << 24u) | (pitch_pct << 16u) | vol_u16;
    snapshots_.push_command(cmd);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

void SkollaEngine::control_audio(uint32_t voice_id_or_bus, SkollaAudioControlAction action,
                               float value) {
    float v = (std::isfinite(value) && value > 0.0f) ? value : 0.0f;
    if (v > 10.0f) {
        v = 10.0f;
    }
    SkollaCommand cmd{};
    cmd.type = static_cast<uint32_t>(SKOLLA_CMD_AUDIO_CONTROL);
    cmd.handle_id = voice_id_or_bus;
    cmd.secondary_id = static_cast<uint32_t>(action);
    cmd.payload = static_cast<uint32_t>(std::lround(v * 1000.0f));
    snapshots_.push_command(cmd);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

void SkollaEngine::set_audio_bus_volume(SkollaAudioBus bus, float volume, bool muted) {
    float vol = (std::isfinite(volume) && volume > 0.0f) ? volume : 0.0f;
    if (vol > 2.0f) {
        vol = 2.0f;
    }
    SkollaCommand cmd{};
    cmd.type = static_cast<uint32_t>(SKOLLA_CMD_AUDIO_BUS_VOLUME);
    cmd.handle_id = static_cast<uint32_t>(bus);
    cmd.secondary_id = muted ? 1u : 0u;
    cmd.payload = static_cast<uint32_t>(std::lround(vol * 1000.0f));
    snapshots_.push_command(cmd);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

void SkollaEngine::emit_host_action(SkollaHostAction action) {
    SkollaCommand cmd{};
    cmd.type = static_cast<uint32_t>(SKOLLA_CMD_HOST_ACTION);
    cmd.handle_id = static_cast<uint32_t>(action);
    snapshots_.push_command(cmd);
    stats_.commands_emitted.fetch_add(1u, std::memory_order_relaxed);
}

void SkollaEngine::set_camera(const SkollaCameraState& camera) {
    if (!std::isfinite(camera.px) || !std::isfinite(camera.py) || !std::isfinite(camera.pz) ||
        !std::isfinite(camera.qx) || !std::isfinite(camera.qy) || !std::isfinite(camera.qz) ||
        !std::isfinite(camera.qw) || !std::isfinite(camera.fov_y_deg) ||
        !std::isfinite(camera.near_plane) || !std::isfinite(camera.far_plane) ||
        !std::isfinite(camera.ortho_size)) {
        SKOLLA_LOG_WARN("set_camera: rejected non-finite camera parameters");
        return;
    }
    SkollaCameraState sanitized = camera;
    const math::Quat q = math::quat_normalize({camera.qx, camera.qy, camera.qz, camera.qw});
    sanitized.qx = q.x;
    sanitized.qy = q.y;
    sanitized.qz = q.z;
    sanitized.qw = q.w;
    sanitized.fov_y_deg = std::clamp(sanitized.fov_y_deg, 5.0f, 170.0f);
    sanitized.near_plane = std::max(0.01f, sanitized.near_plane);
    sanitized.far_plane = std::max(sanitized.near_plane + 1.0f, sanitized.far_plane);
    sanitized.ortho_size = std::max(0.1f, sanitized.ortho_size);
    camera_ = sanitized;
}

void SkollaEngine::set_time_scale(float scale) {
    if (!std::isfinite(scale) || scale < 0.0f) {
        SKOLLA_LOG_WARN("set_time_scale: rejected invalid time_scale=%f", static_cast<double>(scale));
        return;
    }
    time_scale_ = std::clamp(scale, 0.0f, 10.0f);
}

entt::entity SkollaEngine::create_entity(const math::TRS& local_trs, uint32_t asset_id,
                                       uint32_t flags) {
    const entt::entity entity = registry_.create();
    registry_.emplace<RootTag>(entity);
    registry_.emplace<LocalTransform>(entity, local_trs);
    registry_.emplace<WorldTransform>(entity, local_trs);
    registry_.emplace<Renderable>(entity, asset_id, flags, 0u);
    stats_.entities_created.fetch_add(1u, std::memory_order_relaxed);
    return entity;
}

bool SkollaEngine::attach(entt::entity parent, entt::entity child) {
    if (!hierarchy::attach_child(registry_, parent, child)) {
        return false;
    }
    mark_composition_dirty_(child);
    return true;
}

void SkollaEngine::detach(entt::entity child) {
    hierarchy::detach_child(registry_, child);
    mark_composition_dirty_(child);
    if (registry_.valid(child)) {
        registry_.remove<PrevLocalTransform>(child);
    }
}

void SkollaEngine::destroy_entity(entt::entity entity) {
    if (!registry_.valid(entity)) {
        SKOLLA_LOG_WARN("destroy_entity called on invalid entity %u",
                      static_cast<uint32_t>(entt::to_integral(entity)));
        return;
    }

    // 1) Unlink the subtree root from its parent and sibling chain FIRST so
    //    no surviving parent or sibling retains a dangling entity reference.
    hierarchy::unlink_from_parent(registry_, entity);

    // 2) Collect the subtree before destroying components so we emit one
    //    SKOLLA_CMD_DESTROY per host-instantiated renderable.
    destroy_scratch_.clear();
    hierarchy::collect_subtree(registry_, entity, destroy_scratch_);

    uint32_t destroyed_commands = 0u;
    for (const entt::entity e : destroy_scratch_) {
        if (const auto* rh = registry_.try_get<RenderHandle>(e); rh != nullptr && rh->value != 0u) {
            SkollaCommand cmd{};
            cmd.type = static_cast<uint32_t>(SKOLLA_CMD_DESTROY);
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

void SkollaEngine::set_local_transform(entt::entity entity, const math::TRS& trs) {
    if (!registry_.valid(entity) || !registry_.all_of<LocalTransform>(entity)) {
        SKOLLA_LOG_WARN("set_local_transform on invalid/transform-less entity %u",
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

SkollaResult SkollaEngine::push_input(const SkollaInputEvent* events, uint32_t count) noexcept {
    if (count == 0u) {
        return SKOLLA_OK;
    }
    if (events == nullptr) {
        SKOLLA_LOG_WARN("push_input: null event array with count=%u ignored", count);
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    const uint32_t staged = input_queue_.try_push_batch(events, count);
    stats_.inputs_received.fetch_add(staged, std::memory_order_relaxed);
    const uint32_t dropped = count - staged;
    if (dropped > 0u) {
        stats_.inputs_dropped.fetch_add(dropped, std::memory_order_relaxed);
        return SKOLLA_ERR_QUEUE_FULL;
    }
    return SKOLLA_OK;
}

SkollaResult SkollaEngine::push_poses(const SkollaPoseEvent* poses, uint32_t count) noexcept {
    if (count == 0u) {
        return SKOLLA_OK;
    }
    if (poses == nullptr) {
        SKOLLA_LOG_WARN("push_poses: null pose array with count=%u ignored", count);
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    const uint32_t staged = pose_queue_.try_push_batch(poses, count);
    stats_.poses_received.fetch_add(staged, std::memory_order_relaxed);
    const uint32_t dropped = count - staged;
    if (dropped > 0u) {
        stats_.poses_dropped.fetch_add(dropped, std::memory_order_relaxed);
        return SKOLLA_ERR_QUEUE_FULL;
    }
    return SKOLLA_OK;
}

SkollaResult SkollaEngine::step(float delta_time) {
    if (sim_worker_.is_running()) {
        SKOLLA_LOG_WARN("step: ignored while dedicated simulation worker thread is active");
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    return step_internal_(delta_time);
}

void SkollaEngine::run_fixed_physics_step_(float fixed_dt) {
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
            wasm_runtime_->execute_fixed_systems(*this, fixed_dt, time_scale_, frame_counter_,
                                                 fixed_events_, fixed_poses_, fixed_ui_events_);
            fixed_events_.clear();
            fixed_poses_.clear();
            fixed_ui_events_.clear();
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

SkollaResult SkollaEngine::step_internal_(float delta_time) {
    const log::SinkContext log_context(log_sink_);
    if (!std::isfinite(delta_time) || delta_time < 0.0f) {
        SKOLLA_LOG_WARN("step: rejected invalid delta_time=%f", static_cast<double>(delta_time));
        return SKOLLA_ERR_INVALID_ARGUMENT;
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

    // 2) Gameplay systems: Phase 1 demo systems + Phase 3 batched WASM systems
    //    + Phase 4 RmlUi canonical input dispatch.
    //    The UI sees events first and annotates them (ui_flags); it never
    //    removes any, so gameplay systems decide what to ignore.
    const float unscaled_dt = delta_time;
    const float scaled_dt = delta_time * time_scale_;
    for (SkollaInputEvent& ev : drained_events_) {
        ev.ui_flags = 0u;
    }
    apply_viewport_events_();
    drained_ui_events_.clear();
    if (ui_system_ != nullptr) {
        if (!drained_events_.empty()) {
            ui_system_->process_inputs(drained_events_);
        }
        ui_system_->drain_wasm_events(drained_ui_events_);
    }
    demo::update_wave_system(registry_, demo_state_, scaled_dt, drained_events_);
    demo::update_orbit_system(registry_, scaled_dt);
    if (wasm_runtime_ != nullptr && wasm_runtime_->has_variable_systems()) {
        wasm_runtime_->execute_variable_systems(*this, scaled_dt, unscaled_dt, time_scale_,
                                                frame_counter_, drained_events_, drained_poses_,
                                                drained_ui_events_);
    }
    // Re-read scaled_dt in case WASM toggled time_scale_ (e.g. Pause Menu) this frame.
    const float post_scaled_dt = unscaled_dt * time_scale_;
    if (input_drops != seen_input_drops_) {
        // A dropped RELEASE would leave its key held forever. Release all
        // keys AFTER the batch, so a queued PRESS cannot set them again.
        SKOLLA_LOG_WARN("input queue overflow: %u events dropped, releasing held keys",
                      input_drops - seen_input_drops_);
        demo_state_.held_mask = 0u;
        if (ui_system_ != nullptr) {
            ui_system_->release_all_inputs();
        }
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
        append_capped(fixed_ui_events_, drained_ui_events_, 256u);
    } else {
        fixed_events_.clear();
        fixed_poses_.clear();
        fixed_ui_events_.clear();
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

        physics_accumulator_ += static_cast<double>(post_scaled_dt);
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

    // 5) Phase 4 skeletal animation playback advance + flatten visible
    //    renderables (including ozz-animation bone matrices) + Phase 4 RmlUi
    //    layout/render straight into the simulation-owned write buffer.
    if (animation_system_ != nullptr) {
        animation_system_->advance(registry_, post_scaled_dt);
    }
    if (interpolation_enabled_) {
        hierarchy::build_render_poses(registry_, interpolation_alpha_, traversal_scratch_);
    } else {
        registry_.clear<RenderPose>();
    }
    SnapshotManager::FrameBuffer& buffer = snapshots_.begin_write();
    buffer.snapshot.camera = camera_;
    buffer.snapshot.sim_time_scale = time_scale_;
    buffer.snapshot.reserved0 = 0u;
    flatten_renderables_(buffer);
    if (ui_system_ != nullptr) {
        ui_system_->update_and_render(unscaled_dt, buffer.ui_vertices, buffer.ui_indices,
                                      buffer.ui_commands);
        announce_ui_changes_();
    }

    // 6) Commit write buffer into the triple-buffer mailbox and publish any
    //    staged durable lifecycle/asset/haptic commands.
    snapshots_.commit_write(frame_counter_);
    return SKOLLA_OK;
}

void SkollaEngine::flatten_renderables_(SnapshotManager::FrameBuffer& buffer) {
    // Pass 0 (cold path): assign stable RenderHandles only to newly created
    // renderables that do not have one yet, avoiding a per-entity branch in
    // the hot transform flattening loop.
    uint32_t instantiated = 0u;
    auto uninitialized = registry_.view<const Renderable>(entt::exclude<RenderHandle>);
    for (const entt::entity e : uninitialized) {
        const uint32_t handle = allocate_render_handle_();
        registry_.emplace<RenderHandle>(e, handle);
        SkollaCommand cmd{};
        cmd.type = static_cast<uint32_t>(SKOLLA_CMD_INSTANTIATE);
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
    // 64-byte SkollaRenderTransform records, and tally per-(asset_id, shadows)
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
    const bool has_skinned = animation_system_ != nullptr &&
                             !registry_.storage<SkinnedMesh>().empty();
    flatten_rigs_.clear();
    if (has_skinned) {
        animation_system_->begin_rigs();
        flatten_rigs_.reserve(hint);
    }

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

        uint32_t bone_count = 0u;
        uint32_t rig = animation::AnimationSystem::kNoRig;
        uint32_t entity_flags = renderable.flags & ~render_flags::kSkinned;
        if (has_skinned) {
            if (const auto* skinned = registry_.try_get<const SkinnedMesh>(e)) {
                rig = animation_system_->queue_rig(e, *skinned, bone_count);
                if (rig != animation::AnimationSystem::kNoRig) {
                    entity_flags |= render_flags::kSkinned;
                }
            }
        }

        const uint32_t shadow_bit = (entity_flags & render_flags::kCastShadows) != 0u ? 1u : 0u;
        const uint32_t skinned_bit = (entity_flags & render_flags::kSkinned) != 0u ? 1u : 0u;
        const uint64_t batch_key = (static_cast<uint64_t>(renderable.asset_id) << 2u) |
                                   (static_cast<uint64_t>(shadow_bit) << 1u) | skinned_bit;
        const uint32_t batch_flags =
            entity_flags & (render_flags::kCastShadows | render_flags::kSkinned);

        uint32_t bucket_idx = 0u;
        const auto it = batch_lookup_.find(batch_key);
        if (it == batch_lookup_.end()) {
            // Bucket before lookup entry: if either allocation throws, the
            // lookup never holds an index past the end of batch_buckets_.
            bucket_idx = static_cast<uint32_t>(batch_buckets_.size());
            batch_buckets_.push_back(BatchBucket{
                batch_key,
                renderable.asset_id,
                batch_flags,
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

        SkollaRenderTransform& out = flatten_scratch_.emplace_back();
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
        out.flags = entity_flags;
        out.render_handle = handle;
        out.bone_offset = 0u; // assigned once the batch order is known
        out.bone_count = bone_count;
        out.tint_rgba = renderable.tint_rgba;

        flatten_bucket_indices_.push_back(bucket_idx);
        if (has_skinned) {
            flatten_rigs_.push_back(rig);
        }
    }

    const size_t total = flatten_scratch_.size();
    if (total == 0u) {
        return;
    }

    // Fast path: single active batch requires zero scatter copy.
    if (active_buckets_.size() == 1u) {
        const BatchBucket& only = batch_buckets_[active_buckets_[0]];
        buffer.transforms.swap(flatten_scratch_);
        buffer.batches.push_back(SkollaRenderBatch{
            only.asset_id,
            0u,
            static_cast<uint32_t>(total),
            only.flags,
        });
        if (has_skinned) {
            evaluate_bones_(buffer, flatten_rigs_);
        }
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
        buffer.batches.push_back(SkollaRenderBatch{
            bucket.asset_id,
            offset,
            bucket.count,
            bucket.flags,
        });
        offset += bucket.count;
    }

    // Scatter into contiguous batch slices.
    buffer.transforms.resize(total);
    if (has_skinned) {
        batched_rigs_.resize(total);
    }
    for (size_t i = 0; i < total; ++i) {
        const uint32_t dest = batch_buckets_[flatten_bucket_indices_[i]].cursor++;
        buffer.transforms[dest] = flatten_scratch_[i];
        if (has_skinned) {
            batched_rigs_[dest] = flatten_rigs_[i];
        }
    }
    if (has_skinned) {
        evaluate_bones_(buffer, batched_rigs_);
    }
}

void SkollaEngine::evaluate_bones_(SnapshotManager::FrameBuffer& buffer,
                                 const std::vector<uint32_t>& rigs) {
    // Offsets follow the instance order, so each batch's bones are contiguous.
    uint32_t bones = 0u;
    for (size_t i = 0; i < rigs.size(); ++i) {
        if (rigs[i] == animation::AnimationSystem::kNoRig) {
            continue;
        }
        SkollaRenderTransform& transform = buffer.transforms[i];
        transform.bone_offset = bones;
        animation_system_->set_rig_offset(rigs[i], bones);
        bones += transform.bone_count;
    }
    buffer.bone_matrices.resize(bones);
    animation_system_->evaluate_rigs(buffer.bone_matrices.data());
}

SkollaResult SkollaEngine::swap_and_poll(SkollaFrameSnapshot* out) {
    if (out == nullptr) {
        SKOLLA_LOG_WARN("swap_and_poll: null out_snapshot pointer; no poll performed");
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    snapshots_.poll(out);
    stats_.frames_published.fetch_add(1u, std::memory_order_relaxed);
    return SKOLLA_OK;
}

EngineStatsSnapshot SkollaEngine::stats() const noexcept {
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

} // namespace skolla
