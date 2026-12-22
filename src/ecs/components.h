/**
 * @file components.h
 * @brief ECS component definitions (EnTT sparse-set storage).
 *
 * Components are plain aggregates so EnTT can move them around in bulk and
 * so future phases (archetype optimizer, WASM batch copy) can memcpy slices
 * of them directly into linear memory.
 */

#ifndef META_ENGINE_ECS_COMPONENTS_H
#define META_ENGINE_ECS_COMPONENTS_H

#include <entt/entt.hpp>

#include "core/math.h"

namespace meta {

/**
 * @brief Bitmask values for MetaRenderTransform::flags.
 *
 * Kept internal (not in the C-ABI header) until the full flag set is frozen;
 * the C-ABI field is documented as a bitmask so hosts already treat it as
 * opaque except for bits they know.
 */
namespace render_flags {
    constexpr uint32_t kVisible     = 1u << 0; /**< Include in GPU instancing batch. */
    constexpr uint32_t kDirty       = 1u << 1; /**< Transform changed since last frame. */
    constexpr uint32_t kCastShadows = 1u << 2; /**< Participate in host shadow passes. */
} // namespace render_flags

/**
 * @brief Local (parent-space) translation-rotation-scale of an entity.
 *
 * Presence implies this entity participates in hierarchy propagation and
 * will receive a WorldTransform each step.
 */
struct LocalTransform {
    math::TRS trs;
};

/**
 * @brief World (root-space) TRS, recomputed from the hierarchy every step.
 * Written by hierarchy::update_world_transforms(); read by the flatten pass.
 */
struct WorldTransform {
    math::TRS trs;
};

/**
 * @brief Hierarchy tree linkage (first-child / prev-sibling / next-sibling).
 *
 * WHY linked-list children instead of a parent->vector<child> layout:
 * children stay O(1) to relink (no vector churn, stable on reallocation),
 * and the whole tree is traversed in one contiguous DFS pass using only
 * these four indices - no recursion, no allocation.
 */
struct HierarchyNode {
    entt::entity parent{entt::null};
    entt::entity first_child{entt::null};
    entt::entity prev_sibling{entt::null};
    entt::entity next_sibling{entt::null};
};

/**
 * @brief Marks an entity as renderable; carried verbatim into the snapshot's
 *        MetaRenderTransform (asset_id + flags) so the host can batch it.
 */
struct Renderable {
    uint32_t asset_id{0};
    uint32_t flags{render_flags::kVisible | render_flags::kCastShadows};
};

/**
 * @brief Stable host-facing render instance id assigned on first flatten.
 *
 * Value 0 is reserved (never assigned): it marks "not yet known to the
 * host", which is how the engine knows it must emit META_CMD_INSTANTIATE.
 * The id stays stable across frames even though EnTT entity ids may be
 * recycled after destruction.
 */
struct RenderHandle {
    uint32_t value{0};
};

// ---------------------------------------------------------------------------
// Phase 1 demo components (Interpreted-Mode placeholder gameplay).
//
// These tags drive the Unity demo until the WASM system runtime lands in
// Phase 3, at which point .wasm modules authored against the component
// slices replace them. They are scene-loader-created, never hand-placed.
// ---------------------------------------------------------------------------

/**
 * @brief Marks a wave-grid cube: local Y animates as a sine field around
 *        DemoWave::base_position (authored by the scene loader).
 */
struct DemoWave {
    math::Vec3 base_position;
};

/**
 * @brief Marks an orbiting body: its LOCAL position rotates around its
 *        parent's origin on a circle of `radius` at angular speed `speed`.
 */
struct DemoOrbit {
    float radius{0.0f};
    float speed{0.0f};
    float angle{0.0f};
};

} // namespace meta

#endif /* META_ENGINE_ECS_COMPONENTS_H */
