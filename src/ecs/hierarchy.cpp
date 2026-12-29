/**
 * @file hierarchy.cpp
 * @brief Hierarchy tree bookkeeping and world-transform propagation.
 */

#include "ecs/hierarchy.h"

#include "core/log.h"
#include "ecs/components.h"

namespace skolla::hierarchy {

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

/**
 * @brief True if Jolt owns this entity's world pose. Dynamic bodies are
 *        simulated in world space, so their parent must not drag them; their
 *        LocalTransform is derived from the pose instead.
 */
bool is_simulated(const entt::registry& registry, entt::entity e) {
    const auto* h = registry.try_get<PhysicsBodyHandle>(e);
    return h != nullptr && h->motion_type == BodyMotionType::Dynamic && !h->needs_teleport &&
           h->body_id != PhysicsBodyHandle::kInvalidBodyId;
}

/** @brief Invokes `fn(child)` for every direct child of `parent`. */
template <typename Fn>
void for_each_child(const entt::registry& registry, entt::entity parent, Fn&& fn) {
    const auto* node = registry.try_get<HierarchyNode>(parent);
    if (node == nullptr) {
        return;
    }
    for (entt::entity c = node->first_child; c != entt::null && registry.valid(c);) {
        const auto* cnode = registry.try_get<HierarchyNode>(c);
        const entt::entity next = (cnode != nullptr) ? cnode->next_sibling : entt::null;
        fn(c);
        c = next;
    }
}

/** @brief True if the entity is a Dynamic body (it has its own world history). */
bool is_dynamic_body(const entt::registry& registry, entt::entity e) {
    const auto* h = registry.try_get<PhysicsBodyHandle>(e);
    return h != nullptr && h->motion_type == BodyMotionType::Dynamic &&
           h->body_id != PhysicsBodyHandle::kInvalidBodyId;
}

/** @brief World transform of a hierarchy root: its local one, rotation made unit. */
math::TRS root_world(math::TRS trs) {
    // Defensive fast-path normalization: already-unit quaternions skip sqrt(),
    // while non-unit or NaN rotations (e.g. from WASM systems) are normalized
    // before reaching children or the host renderer.
    const math::Quat& q = trs.rotation;
    const float len_sq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!(std::fabs(len_sq - 1.0f) <= 1e-5f)) {
        trs.rotation = math::quat_normalize(q);
    }
    return trs;
}

/** @brief Composes WorldTransform down the subtree below `top`. */
void propagate_subtree(entt::registry& registry, entt::entity top,
                       std::vector<entt::entity>& traversal_scratch, bool any_bodies) {
    traversal_scratch.clear();
    traversal_scratch.push_back(top);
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
                if (any_bodies && is_simulated(registry, c)) {
                    registry.get<LocalTransform>(c).trs = math::inverse_compose(
                        current_world, registry.get<WorldTransform>(c).trs);
                } else {
                    registry.get<WorldTransform>(c).trs =
                        math::compose(current_world, registry.get<LocalTransform>(c).trs);
                }
                if (cnode != nullptr && cnode->first_child != entt::null) {
                    traversal_scratch.push_back(c);
                }
            }
            c = next;
        }
    }
}

} // namespace

bool has_children(const entt::registry& registry, entt::entity e) {
    const auto* node = registry.try_get<HierarchyNode>(e);
    return node != nullptr && node->first_child != entt::null;
}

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
        SKOLLA_LOG_WARN("attach_child rejected: invalid parent/child (parent=%u child=%u)",
                      static_cast<uint32_t>(entt::to_integral(parent)),
                      static_cast<uint32_t>(entt::to_integral(child)));
        return false;
    }

    // Cycle check: attaching an ancestor under its own descendant would cause
    // an infinite loop during DFS transform propagation and subtree teardown.
    if (is_ancestor(registry, child, parent)) {
        SKOLLA_LOG_ERROR("attach_child rejected: cycle detected (parent=%u child=%u)",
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
    // Checked once so non-physics scenes pay no per-entity lookup.
    const bool any_bodies = !registry.storage<PhysicsBodyHandle>().empty();

    // Contiguous pass over all root entities (O(roots), zero stale entries).
    auto roots = registry.view<const RootTag, const LocalTransform, WorldTransform>();
    for (const entt::entity root : roots) {
        if (any_bodies && is_simulated(registry, root)) {
            registry.get<LocalTransform>(root).trs = roots.get<WorldTransform>(root).trs;
        } else {
            roots.get<WorldTransform>(root).trs =
                root_world(roots.get<const LocalTransform>(root).trs);
        }

        // Fast path: childless roots (e.g. instanced props, projectiles, wave
        // cubes) finish in a single struct copy without touching the DFS stack.
        if (has_children(registry, root)) {
            propagate_subtree(registry, root, traversal_scratch, any_bodies);
        }
    }
}

math::TRS resolve_world_transform(const entt::registry& registry, entt::entity entity,
                                  std::vector<entt::entity>& chain_scratch) {
    // Climb to the first transform that does not derive from a parent.
    chain_scratch.clear();
    entt::entity top = entity;
    bool simulated = is_simulated(registry, top);
    while (!simulated) {
        const auto* node = registry.try_get<HierarchyNode>(top);
        if (node == nullptr || node->parent == entt::null || !registry.valid(node->parent) ||
            !registry.all_of<LocalTransform, WorldTransform>(node->parent)) {
            break;
        }
        chain_scratch.push_back(top);
        top = node->parent;
        simulated = is_simulated(registry, top);
    }

    math::TRS world = simulated ? registry.get<const WorldTransform>(top).trs
                                : root_world(registry.get<const LocalTransform>(top).trs);
    for (auto it = chain_scratch.rbegin(); it != chain_scratch.rend(); ++it) {
        world = math::compose(world, registry.get<const LocalTransform>(*it).trs);
    }
    return world;
}

void update_moved_body_subtrees(entt::registry& registry,
                                std::vector<entt::entity>& traversal_scratch) {
    auto view = registry.view<const HierarchyNode, const MovedBodyTag>();
    for (const entt::entity e : view) {
        if (!is_simulated(registry, e)) {
            continue; // Kinematic bodies are not moved by the physics step.
        }
        const auto& node = view.get<const HierarchyNode>(e);
        if (node.parent != entt::null && registry.valid(node.parent) &&
            registry.all_of<WorldTransform>(node.parent)) {
            registry.get<LocalTransform>(e).trs = math::inverse_compose(
                registry.get<const WorldTransform>(node.parent).trs,
                registry.get<const WorldTransform>(e).trs);
        }
        if (node.first_child != entt::null) {
            propagate_subtree(registry, e, traversal_scratch, true);
        }
    }
}

void snapshot_previous_transforms(entt::registry& registry,
                                  std::vector<entt::entity>& traversal_scratch) {
    // Only bodies that moved in the last tick differ from their history.
    auto moved = registry.view<PrevWorldTransform, const WorldTransform, const MovedBodyTag>();
    for (const entt::entity e : moved) {
        moved.get<PrevWorldTransform>(e).trs = moved.get<const WorldTransform>(e).trs;
    }
    registry.clear<MovedBodyTag>();

    // Local histories of the bodies' descendants. Sleeping bodies are included:
    // the fixed-step callback may animate their children.
    traversal_scratch.clear();
    auto parents = registry.view<const PrevWorldTransform, const HierarchyNode>();
    for (const entt::entity e : parents) {
        if (parents.get<const HierarchyNode>(e).first_child != entt::null) {
            traversal_scratch.push_back(e);
        }
    }

    while (!traversal_scratch.empty()) {
        const entt::entity current = traversal_scratch.back();
        traversal_scratch.pop_back();
        for_each_child(registry, current, [&](entt::entity c) {
            // Dynamic bodies keep their own world history.
            if (is_dynamic_body(registry, c) || !registry.all_of<LocalTransform>(c)) {
                return;
            }
            const math::TRS local = registry.get<const LocalTransform>(c).trs;
            registry.emplace_or_replace<PrevLocalTransform>(c, local, local);
            // Children that are bodies are in the list already.
            if (has_children(registry, c) && !registry.all_of<PrevWorldTransform>(c)) {
                traversal_scratch.push_back(c);
            }
        });
    }
}

void commit_fixed_step_locals(entt::registry& registry) {
    auto view = registry.view<PrevLocalTransform, const LocalTransform>();
    for (const entt::entity e : view) {
        view.get<PrevLocalTransform>(e).synced = view.get<const LocalTransform>(e).trs;
    }
}

void snap_externally_changed_locals(entt::registry& registry) {
    auto view = registry.view<PrevLocalTransform, const LocalTransform>();
    for (const entt::entity e : view) {
        auto& history = view.get<PrevLocalTransform>(e);
        const math::TRS& local = view.get<const LocalTransform>(e).trs;
        if (!math::same_bits(local, history.synced)) {
            history.prev = local;
            history.synced = local;
        }
    }
}

void build_render_poses(entt::registry& registry, float alpha,
                        std::vector<entt::entity>& traversal_scratch) {
    registry.clear<RenderPose>();
    traversal_scratch.clear();

    // 1) Bodies that moved and have their own world history. Carried bodies are
    //    composed from their carrier below, so they stay rigidly attached.
    auto moved = registry.view<const PrevWorldTransform, const WorldTransform,
                               const PhysicsBodyHandle, const MovedBodyTag>();
    for (const entt::entity e : moved) {
        const auto& handle = moved.get<const PhysicsBodyHandle>(e);
        if (handle.body_id == PhysicsBodyHandle::kInvalidBodyId ||
            (handle.motion_type == BodyMotionType::Kinematic &&
             (handle.frame_driven || registry.all_of<CarriedBodyTag>(e)))) {
            continue;
        }
        registry.emplace<RenderPose>(e, math::trs_lerp(moved.get<const PrevWorldTransform>(e).trs,
                                                       moved.get<const WorldTransform>(e).trs,
                                                       alpha));
    }

    // 2) Descendants compose from their parent's pose. A sleeping Dynamic body
    //    has no RenderPose: its WorldTransform is its pose.
    auto parents = registry.view<const PhysicsBodyHandle, const HierarchyNode>();
    for (const entt::entity e : parents) {
        if (parents.get<const HierarchyNode>(e).first_child != entt::null &&
            (registry.all_of<RenderPose>(e) || is_dynamic_body(registry, e))) {
            traversal_scratch.push_back(e);
        }
    }

    while (!traversal_scratch.empty()) {
        const entt::entity current = traversal_scratch.back();
        traversal_scratch.pop_back();
        const auto* pose = registry.try_get<const RenderPose>(current);
        const math::TRS parent_pose =
            pose != nullptr ? pose->trs : registry.get<const WorldTransform>(current).trs;
        for_each_child(registry, current, [&](entt::entity c) {
            if (registry.all_of<RenderPose>(c) || is_dynamic_body(registry, c) ||
                !registry.all_of<LocalTransform>(c)) {
                return;
            }
            math::TRS local = registry.get<const LocalTransform>(c).trs;
            if (const auto* history = registry.try_get<const PrevLocalTransform>(c)) {
                local = math::trs_lerp(history->prev, local, alpha);
            }
            registry.emplace<RenderPose>(c, math::compose(parent_pose, local));
            if (has_children(registry, c)) {
                traversal_scratch.push_back(c);
            }
        });
    }
}

void sync_subtree_teleport(entt::registry& registry, entt::entity root,
                           std::vector<entt::entity>& traversal_scratch) {
    if (!registry.valid(root) || !registry.all_of<WorldTransform>(root)) {
        return;
    }
    if (auto* prev = registry.try_get<PrevWorldTransform>(root)) {
        prev->trs = registry.get<const WorldTransform>(root).trs;
    }

    traversal_scratch.clear();
    const auto* root_node = registry.try_get<HierarchyNode>(root);
    if (root_node == nullptr || root_node->first_child == entt::null) {
        return;
    }

    traversal_scratch.push_back(root);
    while (!traversal_scratch.empty()) {
        const entt::entity current = traversal_scratch.back();
        traversal_scratch.pop_back();
        const math::TRS current_world = registry.get<const WorldTransform>(current).trs;

        const auto* node = registry.try_get<HierarchyNode>(current);
        if (node == nullptr) {
            continue;
        }
        for (entt::entity c = node->first_child; c != entt::null && registry.valid(c);) {
            const auto* cnode = registry.try_get<HierarchyNode>(c);
            const entt::entity next = (cnode != nullptr) ? cnode->next_sibling : entt::null;
            if (registry.all_of<LocalTransform, WorldTransform>(c)) {
                const math::TRS cw = math::compose(current_world, registry.get<const LocalTransform>(c).trs);
                registry.get<WorldTransform>(c).trs = cw;
                if (auto* cp = registry.try_get<PrevWorldTransform>(c)) {
                    cp->trs = cw;
                }
                if (cnode != nullptr && cnode->first_child != entt::null) {
                    traversal_scratch.push_back(c);
                }
            }
            c = next;
        }
    }
}

} // namespace skolla::hierarchy
