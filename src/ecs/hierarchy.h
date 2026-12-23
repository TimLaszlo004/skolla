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
 * @note Thread-safety: simulation thread only.
 */
void update_world_transforms(entt::registry& registry,
                             std::vector<entt::entity>& traversal_scratch);

} // namespace meta::hierarchy

#endif /* META_ENGINE_ECS_HIERARCHY_H */
