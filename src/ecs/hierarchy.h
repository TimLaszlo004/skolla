/**
 * @file hierarchy.h
 * @brief Hierarchy tree bookkeeping and local->world transform propagation.
 *
 * The tree is encoded in the HierarchyNode component (parent + sibling
 * links); roots are tracked separately for O(roots) DFS starts instead of
 * scanning all entities for parentless nodes every frame.
 */

#ifndef META_ENGINE_ECS_HIERARCHY_H
#define META_ENGINE_ECS_HIERARCHY_H

#include <vector>

#include <entt/entt.hpp>

#include "core/math.h"

namespace meta::hierarchy {

/**
 * @brief Attaches `child` under `parent` (child becomes parent's first child).
 *
 * Re-parenting is supported: a child that already has a parent is detached
 * first. A previously root-level child is removed from `roots`.
 *
 * @note Thread-safety: simulation/authoring thread only.
 * @note Memory ownership: takes no ownership; pure registry topology edit.
 */
void attach_child(entt::registry& registry, std::vector<entt::entity>& roots,
                  entt::entity parent, entt::entity child);

/**
 * @brief Detaches `child` from its current parent; the child becomes a root.
 *
 * @note Thread-safety: simulation/authoring thread only.
 */
void detach_child(entt::registry& registry, std::vector<entt::entity>& roots,
                  entt::entity child);

/**
 * @brief Collects `entity` and all its descendants (depth-first order).
 *
 * Used by the engine when destroying a subtree so it can emit one
 * META_CMD_DESTROY per previously instantiated renderable before the
 * components are actually removed.
 *
 * @note Thread-safety: simulation/authoring thread only.
 * @note Memory ownership: output vector is caller-owned.
 */
void collect_subtree(const entt::registry& registry, entt::entity entity,
                     std::vector<entt::entity>& out_entities);

/**
 * @brief Propagates LocalTransform to WorldTransform down the whole tree.
 *
 * Iterative depth-first traversal from each root: a parent's world TRS is
 * composed from its local TRS once, and every child composes against the
 * already-finished parent world TRS. No recursion (unbounded tree depth must
 * not risk stack overflow in a headless engine) and no per-frame allocation
 * (the traversal stack reuses caller-provided storage).
 *
 * Entities missing LocalTransform are skipped and logged (scene-authoring
 * bug). A root WITHOUT a HierarchyNode is legal (a childless entity that
 * never had children attached): its world TRS is still updated from its
 * local TRS; the node is only required to *walk children*.
 *
 * @note Thread-safety: simulation thread only.
 */
void update_world_transforms(entt::registry& registry,
                             const std::vector<entt::entity>& roots,
                             std::vector<entt::entity>& traversal_scratch);

} // namespace meta::hierarchy

#endif /* META_ENGINE_ECS_HIERARCHY_H */
