/**
 * @file hierarchy.h
 * @brief Hierarchy tree bookkeeping and local->world transform propagation.
 *
 * Roots are tracked via EnTT's O(1) `RootTag` sparse set; parent/child edges
 * are stored in `HierarchyNode`. All mutations preserve sibling-chain
 * integrity and reject cycles.
 */

#ifndef SKOLLA_ENGINE_ECS_HIERARCHY_H
#define SKOLLA_ENGINE_ECS_HIERARCHY_H

#include <vector>

#include <entt/entt.hpp>

#include "core/math.h"

namespace skolla::hierarchy {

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

/** @brief True if `entity` has at least one child. */
bool has_children(const entt::registry& registry, entt::entity entity);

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
 * @brief Up-to-date world transform of one entity, computed from its ancestor
 *        chain (up to the nearest simulated Dynamic body) without touching the
 *        rest of the world. Matches update_world_transforms() bit for bit.
 *
 * Use it between steps, when WorldTransform may be stale.
 *
 * @note Thread-safety: simulation thread only. `entity` needs Local and
 *       WorldTransform.
 */
math::TRS resolve_world_transform(const entt::registry& registry, entt::entity entity,
                                  std::vector<entt::entity>& chain_scratch);

/**
 * @brief Run after a physics step: propagates only below the Dynamic bodies
 *        tagged MovedBodyTag (and derives their LocalTransform if parented), so
 *        a fixed tick costs nothing for entities physics did not touch.
 *
 * @note Thread-safety: simulation thread only.
 */
void update_moved_body_subtrees(entt::registry& registry,
                                std::vector<entt::entity>& traversal_scratch);

/**
 * @brief Run at the start of each fixed tick: copies WorldTransform ->
 *        PrevWorldTransform for bodies that moved in the last tick (clearing
 *        MovedBodyTag), and LocalTransform -> PrevLocalTransform for every
 *        descendant of a body that is not itself Dynamic.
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
 * @brief Rebuilds every RenderPose: moved Dynamic and tick-driven Kinematic
 *        bodies interpolate Prev -> World by `alpha`; descendants of bodies
 *        (including carried Kinematic ones) compose from the parent's pose.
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

} // namespace skolla::hierarchy

#endif /* SKOLLA_ENGINE_ECS_HIERARCHY_H */
