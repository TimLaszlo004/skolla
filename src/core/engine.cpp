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
} // namespace

MetaEngine::MetaEngine(const MetaEngineConfig& config)
    : log_sink_(config.log_callback, config.log_user_data),
      project_root_(config.project_root_path != nullptr ? config.project_root_path : ""),
      compiled_mode_(config.is_compiled_mode != 0u) {
    if (project_root_.empty()) {
        META_LOG_WARN("engine created without a project root; "
                      "content-driven features (wasm/hierarchy/UI files) will be unavailable");
    } else {
        try_load_project_scene_();
    }
}

void MetaEngine::try_load_project_scene_() {
    const std::string scene_path = project_root_ + "/meta_scene.txt";
    const uint32_t created = scene::load_scene_file(*this, scene_path);
    if (created > 0u) {
        META_LOG_INFO("interpreted mode: loaded %u entities from %s", created, scene_path.c_str());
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
    return hierarchy::attach_child(registry_, parent, child);
}

void MetaEngine::detach(entt::entity child) {
    hierarchy::detach_child(registry_, child);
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

    // 2) Placeholder gameplay systems (WASM batch runtime in Phase 3).
    demo::update_wave_system(registry_, demo_state_, delta_time, drained_events_);
    demo::update_orbit_system(registry_, delta_time);
    if (input_drops != seen_input_drops_) {
        // A dropped RELEASE would leave its key held forever. Release all
        // keys AFTER the batch, so a queued PRESS cannot set them again.
        META_LOG_WARN("input queue overflow: %u events dropped, releasing held keys",
                      input_drops - seen_input_drops_);
        demo_state_.held_mask = 0u;
        seen_input_drops_ = input_drops;
    }

    // 3) Hierarchy propagation: local -> world transforms.
    hierarchy::update_world_transforms(registry_, traversal_scratch_);

    // 4) Flatten visible renderables into asset-grouped contiguous batches on
    //    the simulation-owned write buffer (never races with host reads).
    SnapshotManager::FrameBuffer& buffer = snapshots_.begin_write();
    flatten_renderables_(buffer);

    // 5) Commit write buffer into the triple-buffer mailbox and publish any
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

    for (const entt::entity e : view) {
        const auto& renderable = view.get<const Renderable>(e);
        if ((renderable.flags & render_flags::kVisible) == 0u) {
            continue;
        }
        const auto& world = view.get<const WorldTransform>(e).trs;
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
