/**
 * @file components.h
 * @brief ECS component definitions (EnTT sparse-set storage).
 *
 * Components are plain aggregates so EnTT can pack/move them efficiently and
 * future WASM batch sync passes can copy slices cleanly into linear memory.
 */

#ifndef META_ENGINE_ECS_COMPONENTS_H
#define META_ENGINE_ECS_COMPONENTS_H

#include <entt/entt.hpp>

#include "core/math.h"
#include "meta_engine/meta_engine_c_api.h"

namespace meta {

/** @brief Convenience aliases of the public MetaRenderFlags bitmask. */
namespace render_flags {
    constexpr uint32_t kVisible     = META_RENDER_VISIBLE;
    constexpr uint32_t kDirty       = META_RENDER_DIRTY;
    constexpr uint32_t kCastShadows = META_RENDER_CAST_SHADOWS;
    constexpr uint32_t kSkinned     = META_RENDER_SKINNED;
} // namespace render_flags

/**
 * @brief Empty EnTT tag marking top-level hierarchy roots.
 *
 * WHY a tag component instead of a separate std::vector<entt::entity>:
 * EnTT stores empty tags as zero-payload sparse sets with O(1) insert, O(1)
 * erase (swap-and-pop), automatic cleanup on registry.destroy(), and
 * contiguous dense iteration during transform propagation.
 */
struct RootTag {};

/** @brief Local (parent-space) TRS transform. */
struct LocalTransform {
    math::TRS trs;
};

/** @brief World (root-space) TRS transform, recomputed each step. */
struct WorldTransform {
    math::TRS trs;
};

/**
 * @brief Hierarchy tree linkage (parent / first-child / prev-sibling / next-sibling).
 *
 * Intrusive sibling list keeps re-parenting and detachment O(1) with zero
 * per-node heap allocations.
 */
struct HierarchyNode {
    entt::entity parent{entt::null};
    entt::entity first_child{entt::null};
    entt::entity prev_sibling{entt::null};
    entt::entity next_sibling{entt::null};
};

/** @brief Marks an entity as renderable (carried into MetaRenderTransform). */
struct Renderable {
    uint32_t asset_id{0};
    uint32_t flags{render_flags::kVisible | render_flags::kCastShadows};
};

/**
 * @brief Stable host-facing render instance id assigned on first flatten.
 *        Value 0 is reserved ("not yet announced to host").
 */
struct RenderHandle {
    uint32_t value{0};
};

// ---------------------------------------------------------------------------
// Phase 1 demo placeholder gameplay components (replaced by WASM in Phase 3).
// ---------------------------------------------------------------------------

/** @brief Marks a wave-grid entity animating around base_position. */
struct DemoWave {
    math::Vec3 base_position;
};

/** @brief Marks an orbiting body rotating around its parent's origin. */
struct DemoOrbit {
    float radius{0.0f};
    float speed{0.0f};
    float angle{0.0f};
};

} // namespace meta

#endif /* META_ENGINE_ECS_COMPONENTS_H */
