/**
 * @file hierarchy.h
 * @brief Hierarchy tree bookkeeping and local->world transform propagation.
 *
 * Roots are tracked via EnTT's O(1) `RootTag` sparse set; parent/child edges
 * are stored in `HierarchyNode`. All mutations preserve sibling-chain
 * integrity and reject cycles.
 */

#ifndef META_ENGINE_ECS_HIERARCHY_H
#define META_ENGINE_ECS_HIERARCHY_H

#include <vector>

#include <entt/entt.hpp>

namespace meta::hierarchy {

/**
 * @brief Attaches `child` under `parent` (child becomes parent's first child).
 *
 * Supports re-parenting cleanly (unlinks from old parent without leaving a
 * stale `RootTag`), removes `RootTag` from `child`, and rejects invalid
 * entities, self-attachment, and ancestor-descendant cycles.
 *
 * @return true if attached (or already attached to `parent`); false if rejected.
 * @note Thread-safety: simulation/authoring thread only.
 */
bool attach_child(entt::registry& registry, entt::entity parent, entt::entity child);

/**
 * @brief Unlinks `child` from its parent and sibling chain without adding
 *        `RootTag`. Used internally before re-parenting or subtree destruction
 *        so remaining siblings and parents never retain dangling entity IDs.
 *
 * @note Thread-safety: simulation/authoring thread only.
 */
void unlink_from_parent(entt::registry& registry, entt::entity child);

/**
 * @brief Detaches `child` from its parent and promotes it back to a root
 *        (re-applies `RootTag`).
 *
 * @note Thread-safety: simulation/authoring thread only.
 */
void detach_child(entt::registry& registry, entt::entity child);

/**
 * @brief Collects `entity` and all descendants iteratively (no recursion).
 *
 * @note Thread-safety: simulation/authoring thread only.
 */
void collect_subtree(const entt::registry& registry, entt::entity entity,
                     std::vector<entt::entity>& out_entities);

/**
 * @brief Propagates LocalTransform -> WorldTransform across all roots and
 *        subtrees.
 *
 * Childless roots take a direct O(1) copy fast path without touching the
 * traversal stack; roots with children propagate iteratively via DFS using
 * caller-supplied scratch memory (zero per-frame allocations).
 *
 * Spawned Dynamic bodies are the exception: Jolt owns their world pose, so it
 * is kept and their LocalTransform is derived from it (until a teleport is
 * requested via PhysicsBodyHandle::needs_teleport).
 *
 * @note Thread-safety: simulation thread only.
 */
void update_world_transforms(entt::registry& registry,
                             std::vector<entt::entity>& traversal_scratch);

/**
 * @brief Run at the start of each fixed tick: copies WorldTransform ->
 *        PrevWorldTransform for every body, and LocalTransform ->
 *        PrevLocalTransform for every non-body descendant of a body.
 *
 * @note Thread-safety: simulation thread only.
 */
void snapshot_previous_transforms(entt::registry& registry,
                                  std::vector<entt::entity>& traversal_scratch);

/** @brief Records local transforms written inside the fixed tick (to be interpolated). */
void commit_fixed_step_locals(entt::registry& registry);

/** @brief Snaps history for local transforms written between ticks (not interpolated). */
void snap_externally_changed_locals(entt::registry& registry);

/**
 * @brief Rebuilds every RenderPose: Dynamic and tick-driven Kinematic bodies
 *        interpolate Prev -> World by `alpha`; their descendants compose from
 *        the interpolated parent.
 *
 * @note Thread-safety: simulation thread only.
 */
void build_render_poses(entt::registry& registry, float alpha,
                        std::vector<entt::entity>& traversal_scratch);

/**
 * @brief Propagates WorldTransform and syncs PrevWorldTransform = WorldTransform
 *        for a single entity and its entire subtree (used on teleport to avoid
 *        interpolation streaking across frames).
 *
 * @note Thread-safety: simulation thread only.
 */
void sync_subtree_teleport(entt::registry& registry, entt::entity root,
                           std::vector<entt::entity>& traversal_scratch);

} // namespace meta::hierarchy

#endif /* META_ENGINE_ECS_HIERARCHY_H */
