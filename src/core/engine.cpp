/**
 * @file engine.cpp
 * @brief MetaEngine implementation: per-frame simulation pipeline.
 */

#include "engine.h"

#include <algorithm>
#include <cstring>

#include "core/log.h"
#include "ecs/hierarchy.h"
#include "core/scene_loader.h"

namespace meta {

MetaEngine::MetaEngine(std::string project_root, bool compiled_mode)
    : project_root_(std::move(project_root)), compiled_mode_(compiled_mode) {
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
    if (created > 0) {
        META_LOG_WARN("interpreted mode: loaded %u entities from %s", created, scene_path.c_str());
    }
}

void MetaEngine::register_asset(uint32_t asset_id, const std::string& name) {
    // Command carries a provisional offset of 0; the real byte offset into
    // the snapshot's string arena is patched at snapshot build time, because
    // the arena only exists per frame.
    MetaCommand cmd{};
    cmd.type = static_cast<uint32_t>(META_CMD_REGISTER_ASSET);
    cmd.handle_id = asset_id;
    cmd.secondary_id = 0;
    cmd.path_offset = 0;
    pending_asset_strings_.emplace_back(cmd, name);
    ++stats_.commands_emitted;
}

entt::entity MetaEngine::create_entity(const math::TRS& local_trs, uint32_t asset_id,
                                       uint32_t flags) {
    const entt::entity entity = registry_.create();
    registry_.emplace<LocalTransform>(entity, local_trs);
    registry_.emplace<WorldTransform>(entity, local_trs); // valid even before first step
    registry_.emplace<Renderable>(entity, asset_id, flags);
    // No HierarchyNode yet: entity is a root. roots_ is the DFS entry list;
    // keeping it explicit avoids scanning all entities for parentless nodes.
    roots_.push_back(entity);
    ++stats_.entities_created;
    return entity;
}

void MetaEngine::attach(entt::entity parent, entt::entity child) {
    hierarchy::attach_child(registry_, roots_, parent, child);
}

void MetaEngine::destroy_entity(entt::entity entity) {
    if (!registry_.valid(entity)) {
        META_LOG_WARN("destroy_entity called on invalid entity %d",
                      static_cast<int>(entt::to_integral(entity)));
        return;
    }

    // Collect the subtree first: we must emit META_CMD_DESTROY for every
    // host-instantiated renderable BEFORE components vanish.
    destroy_scratch_.clear();
    hierarchy::collect_subtree(registry_, entity, destroy_scratch_);

    for (const entt::entity e : destroy_scratch_) {
        if (registry_.all_of<RenderHandle>(e)) {
            const uint32_t handle = registry_.get<RenderHandle>(e).value;
            if (handle != 0) { // 0 = never sent to the host, nothing to destroy.
                pending_commands_.push_back(MetaCommand{
                    /*type=*/static_cast<uint32_t>(META_CMD_DESTROY),
                    /*handle_id=*/handle,
                    /*secondary_id=*/0,
                    /*path_offset=*/0,
                });
                ++stats_.commands_emitted;
            }
        }
    }

    // Detach from the topology: remove the subtree root from the roots list
    // (children die with it, so their roots_ entries - if any - are stale and
    // pruned below).
    roots_.erase(std::remove(roots_.begin(), roots_.end(), entity), roots_.end());

    for (const entt::entity e : destroy_scratch_) {
        if (registry_.valid(e)) {
            registry_.destroy(e);
            ++stats_.entities_destroyed;
        }
    }
    // Safety net: drop any root entries whose entities were part of subtrees
    // destroyed by earlier calls (detach-before-destroy leaves stale roots).
    roots_.erase(std::remove_if(roots_.begin(), roots_.end(),
                                [this](entt::entity e) { return !registry_.valid(e); }),
                 roots_.end());
}

void MetaEngine::set_local_transform(entt::entity entity, const math::TRS& trs) {
    if (!registry_.valid(entity) || !registry_.all_of<LocalTransform>(entity)) {
        META_LOG_WARN("set_local_transform on invalid/transform-less entity %d",
                      static_cast<int>(entt::to_integral(entity)));
        return;
    }
    registry_.get<LocalTransform>(entity).trs = trs;
}

uint32_t MetaEngine::push_input(const MetaInputEvent* events, uint32_t count) {
    if (events == nullptr && count != 0) {
        META_LOG_WARN("push_input: null event array with count=%u ignored", count);
        return 0;
    }
    uint32_t staged = 0;
    for (uint32_t i = 0; i < count; ++i) {
        // Bulk staging, one branch per event, zero processing: the queue is
        // drained in a single pass inside step() (plan rule 4.4's spirit -
        // batch, never per-event callbacks across a boundary).
        staged += input_queue_.try_push(events[i]) ? 1u : 0u;
    }
    stats_.inputs_received += staged;
    // Drops are counted (never silent, never blocking): the host can poll
    // stats().inputs_dropped to detect input starvation.
    stats_.inputs_dropped += (count - staged);
    return staged;
}

void MetaEngine::step(float delta_time) {
    ++stats_.steps;
    stats_.last_delta_time = delta_time;

    // 1) Drain the staged input in one bulk pass into the reusable buffer;
    //    gameplay systems (placeholder demo systems now, WASM in Phase 3)
    //    consume the whole batch, never per-event callbacks.
    drained_events_.clear();
    MetaInputEvent event{};
    while (input_queue_.try_pop(event)) {
        drained_events_.push_back(event);
        ++stats_.inputs_processed;
    }

    // 2) Placeholder gameplay systems: mutate LOCAL components in bulk,
    //    before hierarchy propagation composes them into world space.
    demo::update_wave_system(registry_, demo_state_, delta_time, drained_events_);
    demo::update_orbit_system(registry_, delta_time);

    // 3) Hierarchy: local -> world transform propagation for the whole tree.
    hierarchy::update_world_transforms(registry_, roots_, traversal_scratch_);

    // 4) Flatten: one contiguous pass over all renderables into the
    //    write-side buffer (the "single batch" hot-path rule). The buffer
    //    being written is never the one the host is reading.
    SnapshotManager::FrameBuffer& buffer = snapshots_.begin_write();
    buffer.clear();
    flatten_renderables_(buffer);

    // 5) Lifecycle command queue (cold path): destroy commands accumulated
    //    since the last step are appended after the transform batch so the
    //    host drains one flat array. REGISTER_ASSET strings land in the
    //    per-frame string arena with their offsets patched into the commands.
    buffer.commands.insert(buffer.commands.end(), pending_commands_.begin(),
                           pending_commands_.end());
    pending_commands_.clear();
    flush_pending_asset_strings_(buffer);

    // Publishing happens at the frame boundary in swap_and_poll(): the host
    // decides when it is done rendering the previous frame.
}

void MetaEngine::flatten_renderables_(SnapshotManager::FrameBuffer& buffer) {
    auto view = registry_.view<const WorldTransform, const Renderable>();
    buffer.transforms.reserve(view.size_hint());
    for (const entt::entity e : view) {
        const auto& world = view.get<const WorldTransform>(e).trs;
        const auto& renderable = view.get<const Renderable>(e);

        // First time this renderable is flattened: assign a stable host-side
        // handle and announce it once via META_CMD_INSTANTIATE. After that,
        // the host only ever sees the transform stream - no per-entity calls.
        if (!registry_.all_of<RenderHandle>(e)) {
            const uint32_t handle = next_render_handle_++;
            registry_.emplace<RenderHandle>(e, handle);
            buffer.commands.push_back(MetaCommand{
                /*type=*/static_cast<uint32_t>(META_CMD_INSTANTIATE),
                /*handle_id=*/handle,
                /*secondary_id=*/renderable.asset_id,
                /*path_offset=*/0,
            });
            ++stats_.commands_emitted;
        }

        MetaRenderTransform& out = buffer.transforms.emplace_back();
        // Struct-of-arrays -> array-of-structs flattening: field order in
        // MetaRenderTransform matches the TRS member order exactly, so this
        // is straight field copying with no swizzling.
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
    }
}

void MetaEngine::flush_pending_asset_strings_(SnapshotManager::FrameBuffer& buffer) {
    if (pending_asset_strings_.empty()) {
        return;
    }
    // The string arena is per-frame, so an asset URI's final byte offset can
    // only be known here. Append each pending string once (NUL-terminated for
    // cheap host-side reads), patch its offset into the paired command, and
    // deliver both in the same snapshot: the host is contractually required
    // to drain the command queue every frame.
    for (auto& [cmd, name] : pending_asset_strings_) {
        cmd.path_offset = static_cast<uint32_t>(buffer.string_arena.size());
        buffer.string_arena.insert(buffer.string_arena.end(), name.begin(), name.end());
        buffer.string_arena.push_back('\0');
        buffer.commands.push_back(cmd);
    }
    pending_asset_strings_.clear();
}

void MetaEngine::swap_and_poll(MetaFrameSnapshot* out) {
    if (out == nullptr) {
        META_LOG_WARN("swap_and_poll: null out_snapshot pointer; no flip performed");
        return;
    }
    // The one atomic frame-boundary flip; see SnapshotManager::publish().
    snapshots_.publish();
    ++stats_.frames_published;
    *out = snapshots_.published_snapshot();
}

} // namespace meta
