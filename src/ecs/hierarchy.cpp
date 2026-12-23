/**
 * @file hierarchy.cpp
 * @brief Hierarchy tree bookkeeping and world-transform propagation.
 */

#include "ecs/hierarchy.h"

#include "core/log.h"
#include "ecs/components.h"

namespace meta::hierarchy {

namespace {

/** @brief Returns true if `candidate_ancestor` is an ancestor of `node`. */
bool is_ancestor(const entt::registry& registry, entt::entity candidate_ancestor,
                 entt::entity node) {
    entt::entity cur = node;
    while (cur != entt::null && registry.valid(cur)) {
        if (cur == candidate_ancestor) {
            return true;
        }
        const auto* h = registry.try_get<HierarchyNode>(cur);
        if (h == nullptr) {
            break;
        }
        cur = h->parent;
    }
    return false;
}

} // namespace

void unlink_from_parent(entt::registry& registry, entt::entity child) {
    if (!registry.valid(child)) {
        return;
    }
    auto* child_node = registry.try_get<HierarchyNode>(child);
    if (child_node == nullptr || child_node->parent == entt::null) {
        return;
    }

    if (registry.valid(child_node->parent)) {
        if (auto* parent_node = registry.try_get<HierarchyNode>(child_node->parent)) {
            if (parent_node->first_child == child) {
                parent_node->first_child = child_node->next_sibling;
            }
        }
    }
    if (child_node->prev_sibling != entt::null && registry.valid(child_node->prev_sibling)) {
        if (auto* prev_node = registry.try_get<HierarchyNode>(child_node->prev_sibling)) {
            prev_node->next_sibling = child_node->next_sibling;
        }
    }
    if (child_node->next_sibling != entt::null && registry.valid(child_node->next_sibling)) {
        if (auto* next_node = registry.try_get<HierarchyNode>(child_node->next_sibling)) {
            next_node->prev_sibling = child_node->prev_sibling;
        }
    }

    child_node->parent = entt::null;
    child_node->prev_sibling = entt::null;
    child_node->next_sibling = entt::null;
}

bool attach_child(entt::registry& registry, entt::entity parent, entt::entity child) {
    if (!registry.valid(parent) || !registry.valid(child) || parent == child) {
        META_LOG_WARN("attach_child rejected: invalid parent/child (parent=%u child=%u)",
                      static_cast<uint32_t>(entt::to_integral(parent)),
                      static_cast<uint32_t>(entt::to_integral(child)));
        return false;
    }

    // Cycle check: attaching an ancestor under its own descendant would cause
    // an infinite loop during DFS transform propagation and subtree teardown.
    if (is_ancestor(registry, child, parent)) {
        META_LOG_ERROR("attach_child rejected: cycle detected (parent=%u child=%u)",
                       static_cast<uint32_t>(entt::to_integral(parent)),
                       static_cast<uint32_t>(entt::to_integral(child)));
        return false;
    }

    auto& child_node = registry.get_or_emplace<HierarchyNode>(child);
    if (child_node.parent == parent) {
        registry.remove<RootTag>(child);
        return true; // Already attached to this parent.
    }

    // Re-parent path: unlink from old parent WITHOUT re-adding RootTag, and
    // drop RootTag in O(1) so child is never double-processed as both root
    // and child.
    if (child_node.parent != entt::null) {
        unlink_from_parent(registry, child);
    }
    registry.remove<RootTag>(child);

    // Note: get_or_emplace<HierarchyNode>(parent) may reallocate the component
    // pool, so fetch both references carefully after emplacement.
    (void)registry.get_or_emplace<HierarchyNode>(parent);
    auto& cnode = registry.get<HierarchyNode>(child);
    auto& pnode = registry.get<HierarchyNode>(parent);

    cnode.parent = parent;
    cnode.prev_sibling = entt::null;
    cnode.next_sibling = pnode.first_child;
    if (pnode.first_child != entt::null && registry.valid(pnode.first_child)) {
        registry.get<HierarchyNode>(pnode.first_child).prev_sibling = child;
    }
    pnode.first_child = child;
    return true;
}

void detach_child(entt::registry& registry, entt::entity child) {
    if (!registry.valid(child)) {
        return;
    }
    const auto* child_node = registry.try_get<HierarchyNode>(child);
    if (child_node == nullptr || child_node->parent == entt::null) {
        return;
    }
    unlink_from_parent(registry, child);
    registry.emplace_or_replace<RootTag>(child);
}

void collect_subtree(const entt::registry& registry, entt::entity entity,
                     std::vector<entt::entity>& out_entities) {
    if (!registry.valid(entity)) {
        return;
    }
    const size_t start = out_entities.size();
    out_entities.push_back(entity);
    for (size_t i = start; i < out_entities.size(); ++i) {
        const entt::entity current = out_entities[i];
        const auto* node = registry.try_get<HierarchyNode>(current);
        if (node == nullptr) {
            continue;
        }
        for (entt::entity c = node->first_child; c != entt::null && registry.valid(c);) {
            out_entities.push_back(c);
            const auto* cnode = registry.try_get<HierarchyNode>(c);
            c = (cnode != nullptr) ? cnode->next_sibling : entt::null;
        }
    }
}

void update_world_transforms(entt::registry& registry,
                             std::vector<entt::entity>& traversal_scratch) {
    traversal_scratch.clear();

    // Contiguous pass over all root entities (O(roots), zero stale entries).
    auto roots = registry.view<const RootTag, const LocalTransform, WorldTransform>();
    for (const entt::entity root : roots) {
        math::TRS world_trs = roots.get<const LocalTransform>(root).trs;
        // Defensive fast-path normalization: already-unit quaternions skip
        // sqrt(), while non-unit or NaN rotations (e.g. from WASM systems)
        // are normalized before reaching children or the host renderer.
        const math::Quat& q = world_trs.rotation;
        const float len_sq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
        if (!(std::fabs(len_sq - 1.0f) <= 1e-5f)) {
            world_trs.rotation = math::quat_normalize(q);
        }
        roots.get<WorldTransform>(root).trs = world_trs;

        // Fast path: childless roots (e.g. instanced props, projectiles, wave
        // cubes) finish in a single struct copy without touching the DFS stack.
        const auto* root_node = registry.try_get<HierarchyNode>(root);
        if (root_node == nullptr || root_node->first_child == entt::null) {
            continue;
        }

        traversal_scratch.push_back(root);
        while (!traversal_scratch.empty()) {
            const entt::entity current = traversal_scratch.back();
            traversal_scratch.pop_back();
            const math::TRS current_world = registry.get<WorldTransform>(current).trs;

            const auto* node = registry.try_get<HierarchyNode>(current);
            if (node == nullptr) {
                continue;
            }
            for (entt::entity c = node->first_child; c != entt::null && registry.valid(c);) {
                const auto* cnode = registry.try_get<HierarchyNode>(c);
                const entt::entity next = (cnode != nullptr) ? cnode->next_sibling : entt::null;
                if (registry.all_of<LocalTransform, WorldTransform>(c)) {
                    registry.get<WorldTransform>(c).trs =
                        math::compose(current_world, registry.get<LocalTransform>(c).trs);
                    if (cnode != nullptr && cnode->first_child != entt::null) {
                        traversal_scratch.push_back(c);
                    }
                }
                c = next;
            }
        }
    }
}

} // namespace meta::hierarchy
