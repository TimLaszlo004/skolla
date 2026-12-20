/**
 * @file hierarchy.cpp
 * @brief Hierarchy tree bookkeeping and world-transform propagation.
 */

#include "hierarchy.h"

#include <algorithm>

#include "components.h"
#include "core/log.h"

namespace meta::hierarchy {

void attach_child(entt::registry& registry, std::vector<entt::entity>& roots,
                  entt::entity parent, entt::entity child) {
    if (!registry.valid(parent) || !registry.valid(child) || parent == child) {
        META_LOG_WARN("attach_child rejected: invalid parent/child (parent=%d child=%d)",
                      static_cast<int>(entt::to_integral(parent)),
                      static_cast<int>(entt::to_integral(child)));
        return;
    }

    auto& child_node = registry.get_or_emplace<HierarchyNode>(child);

    // Re-parent path: detach from the old parent first so the old sibling
    // chain stays consistent (we never leave dangling sibling links).
    if (child_node.parent != entt::null) {
        detach_child(registry, roots, child);
    } else {
        // Was a root (or brand new): drop it from the roots list.
        roots.erase(std::remove(roots.begin(), roots.end(), child), roots.end());
    }

    child_node.parent = parent;
    child_node.prev_sibling = entt::null;
    child_node.next_sibling = entt::null;

    // Insert as the new first child - O(1), and the common case (attach at
    // creation time) touches exactly one existing link.
    auto& parent_node = registry.get_or_emplace<HierarchyNode>(parent);
    child_node.next_sibling = parent_node.first_child;
    if (parent_node.first_child != entt::null) {
        auto& old_first = registry.get<HierarchyNode>(parent_node.first_child);
        old_first.prev_sibling = child;
    }
    parent_node.first_child = child;
}

void detach_child(entt::registry& registry, std::vector<entt::entity>& roots,
                  entt::entity child) {
    if (!registry.valid(child) || !registry.all_of<HierarchyNode>(child)) {
        return;
    }
    auto& child_node = registry.get<HierarchyNode>(child);
    if (child_node.parent == entt::null) {
        return;
    }

    if (registry.valid(child_node.parent)) {
        auto& parent_node = registry.get<HierarchyNode>(child_node.parent);
        if (parent_node.first_child == child) {
            parent_node.first_child = child_node.next_sibling;
        }
    }
    if (child_node.prev_sibling != entt::null && registry.valid(child_node.prev_sibling)) {
        registry.get<HierarchyNode>(child_node.prev_sibling).next_sibling = child_node.next_sibling;
    }
    if (child_node.next_sibling != entt::null && registry.valid(child_node.next_sibling)) {
        registry.get<HierarchyNode>(child_node.next_sibling).prev_sibling = child_node.prev_sibling;
    }

    child_node.parent = entt::null;
    child_node.prev_sibling = entt::null;
    child_node.next_sibling = entt::null;
    roots.push_back(child);
}

void collect_subtree(const entt::registry& registry, entt::entity entity,
                     std::vector<entt::entity>& out_entities) {
    if (!registry.valid(entity)) {
        return;
    }
    // Depth-first without recursion; out_entities doubles as the traversal
    // stack (children are appended in visit order).
    out_entities.push_back(entity);
    for (size_t i = 0; i < out_entities.size(); ++i) {
        const entt::entity current = out_entities[i];
        if (!registry.all_of<HierarchyNode>(current)) {
            continue;
        }
        for (entt::entity c = registry.get<HierarchyNode>(current).first_child;
             c != entt::null && registry.valid(c);
             c = registry.get<HierarchyNode>(c).next_sibling) {
            out_entities.push_back(c);
        }
    }
}

void update_world_transforms(entt::registry& registry,
                             const std::vector<entt::entity>& roots,
                             std::vector<entt::entity>& traversal_scratch) {
    traversal_scratch.clear();

    for (const entt::entity root : roots) {
        if (!registry.valid(root)) {
            continue; // Stale root entry; caller maintains the list, this is a safety net.
        }
        // Roots are NOT required to carry a HierarchyNode: a childless root
        // (player, meteor, ...) never had a child attached and therefore
        // never needed linkage. Requiring the node here would silently skip
        // exactly those entities - a bug class caught by the Phase 1 demo.
        // Only the transforms are mandatory; a root missing them is a
        // scene-authoring error worth surfacing.
        if (!registry.all_of<LocalTransform, WorldTransform>(root)) {
            META_LOG_WARN("root entity %d missing LocalTransform/WorldTransform; skipped subtree",
                          static_cast<int>(entt::to_integral(root)));
            continue;
        }

        // Root: world = local, verbatim.
        registry.get<WorldTransform>(root).trs = registry.get<LocalTransform>(root).trs;
        traversal_scratch.push_back(root);

        // Iterative DFS: pop a node whose world TRS is final, then push its
        // children after composing each against it. Children are visited in
        // reverse insertion order (stack LIFO), which is fine - sibling
        // order has no semantic effect on transform propagation.
        while (!traversal_scratch.empty()) {
            const entt::entity current = traversal_scratch.back();
            traversal_scratch.pop_back();
            const math::TRS current_world = registry.get<WorldTransform>(current).trs;

            if (!registry.all_of<HierarchyNode>(current)) {
                continue;
            }
            for (entt::entity c = registry.get<HierarchyNode>(current).first_child;
                 c != entt::null && registry.valid(c);
                 c = registry.get<HierarchyNode>(c).next_sibling) {
                if (!registry.all_of<LocalTransform, WorldTransform>(c)) {
                    continue;
                }
                registry.get<WorldTransform>(c).trs =
                    math::compose(current_world, registry.get<LocalTransform>(c).trs);
                traversal_scratch.push_back(c);
            }
        }
    }
}

} // namespace meta::hierarchy
