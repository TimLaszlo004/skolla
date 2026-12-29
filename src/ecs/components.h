/**
 * @file components.h
 * @brief ECS component definitions (EnTT sparse-set storage).
 *
 * Components are plain aggregates so EnTT can pack/move them efficiently and
 * future WASM batch sync passes can copy slices cleanly into linear memory.
 */

#ifndef SKOLLA_ENGINE_ECS_COMPONENTS_H
#define SKOLLA_ENGINE_ECS_COMPONENTS_H

#include <entt/entt.hpp>

#include "core/math.h"
#include "skolla_engine/skolla_engine_c_api.h"

namespace skolla {

/** @brief Convenience aliases of the public SkollaRenderFlags bitmask. */
namespace render_flags {
    constexpr uint32_t kVisible     = SKOLLA_RENDER_VISIBLE;
    constexpr uint32_t kDirty       = SKOLLA_RENDER_DIRTY;
    constexpr uint32_t kCastShadows = SKOLLA_RENDER_CAST_SHADOWS;
    constexpr uint32_t kSkinned     = SKOLLA_RENDER_SKINNED;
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
 * @brief Previous fixed-step world TRS transform for render interpolation.
 *
 * Attached to Dynamic/Kinematic physics bodies so 120/144/240 Hz hosts
 * interpolate smoothly between PrevWorldTransform and WorldTransform by the
 * fixed-step accumulator alpha.
 */
struct PrevWorldTransform {
    math::TRS trs;
};

/**
 * @brief Local-transform history of a hierarchy descendant of a physics body.
 *
 * Descendants are rendered as interpolated_parent * local, which keeps them
 * rigidly attached to a rotating body. Only changes made inside a fixed tick
 * are interpolated; a change made between ticks (per-frame animation) is
 * copied into `prev` as well, so it shows immediately and without judder.
 */
struct PrevLocalTransform {
    math::TRS prev;   /**< LocalTransform at the start of the last fixed tick. */
    math::TRS synced; /**< Last value seen by the fixed loop (detects outside writes). */
};

/**
 * @brief Interpolated world pose used for rendering only. Rebuilt every step;
 *        entities without it render their WorldTransform.
 */
struct RenderPose {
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

/** @brief Marks an entity as renderable (carried into SkollaRenderTransform). */
struct Renderable {
    uint32_t asset_id{0};
    uint32_t flags{render_flags::kVisible | render_flags::kCastShadows};
    uint32_t tint_rgba{0}; /**< Optional 0xAABBGGRR tint/flash; 0 = white/untinted. */
};

/**
 * @brief Stable host-facing render instance id assigned on first flatten.
 *        Value 0 is reserved ("not yet announced to host").
 */
struct RenderHandle {
    uint32_t value{0};
};

// ---------------------------------------------------------------------------
// Phase 2 physics components (Jolt Physics backend, RH Y-up meters).
// Plain aggregates with zero Jolt header dependencies.
// ---------------------------------------------------------------------------

/** @brief Physics body motion type (maps 1:1 to JPH::EMotionType). */
enum class BodyMotionType : uint8_t {
    Static    = 0, /**< Immovable world geometry (floors, walls, terrain). */
    Kinematic = 1, /**< Gameplay/hierarchy-driven body pushing dynamic bodies. */
    Dynamic   = 2  /**< Fully simulated rigid body driven by gravity, forces, collisions. */
};

/** @brief Supported primitive collider shapes. */
enum class ColliderShapeType : uint8_t {
    Box     = 0, /**< half_extents = (hx, hy, hz) in meters. */
    Sphere  = 1, /**< half_extents.x = radius in meters. */
    Capsule = 2  /**< half_extents.x = radius, half_extents.y = cylinder half-height. */
};

/** @brief Primitive collider specification paired with a RigidBody. */
struct Collider {
    ColliderShapeType shape{ColliderShapeType::Box};
    math::Vec3        half_extents{0.5f, 0.5f, 0.5f};
    float             friction{0.5f};
    float             restitution{0.1f};
    uint8_t           is_sensor{0}; /**< Non-zero = trigger volume (no collision response). */
};

/** @brief Rigid body simulation parameters (authored on an ECS entity). */
struct RigidBody {
    BodyMotionType motion_type{BodyMotionType::Dynamic};
    float          mass{1.0f}; /**< Kilograms (> 0 for Dynamic; ignored for Static/Kinematic). */
    float          linear_damping{0.05f};
    float          angular_damping{0.05f};
    float          gravity_factor{1.0f};
    uint8_t        allow_sleeping{1};
    uint8_t        lock_rotation_x{0};
    uint8_t        lock_rotation_y{0};
    uint8_t        lock_rotation_z{0};
    /**
     * Continuous collision detection, for small fast bodies that would pass
     * through thin geometry. Sweeps the shape on ticks where it moves more than
     * 75% of its inner radius. Dynamic non-sensor bodies only; it does not
     * detect sensors or collisions missed by rotating.
     */
    uint8_t        continuous_collision{0};
    math::Vec3     linear_velocity{};  /**< Current / initial linear velocity (m/s, RH Y-up). */
    math::Vec3     angular_velocity{}; /**< Current / initial angular velocity (rad/s, RH Y-up). */
};

/**
 * @brief Internal: a solid Static collider below a Dynamic body. It is a sub
 *        shape of that body's compound shape and has no Jolt body of its own.
 */
struct CompoundPart {
    entt::entity owner{entt::null};
    math::Vec3   position{}; /**< Pose in the owner's body frame, as given to Jolt. */
    math::Quat   rotation{};
    uint32_t     index{0};   /**< Sub shape index in the owner's shape (0 = owner). */
};

/**
 * @brief Internal runtime link between an ECS entity and its Jolt body.
 *
 * Stored as raw JPH::BodyID::GetIndexAndSequenceNumber() so no Jolt headers
 * leak into ECS or engine headers. Destroyed automatically via EnTT's
 * on_destroy<PhysicsBodyHandle>() signal.
 */
struct PhysicsBodyHandle {
    static constexpr uint32_t kInvalidBodyId = 0xFFFFFFFFu;

    uint32_t       body_id{kInvalidBodyId};
    BodyMotionType motion_type{BodyMotionType::Dynamic}; /**< Type the Jolt body was created with. */
    bool           needs_teleport{false};
    bool           frame_driven{false}; /**< Kinematic only: last moved between fixed ticks. */
    math::Vec3     synced_position{};   /**< Last pose handed to Jolt (Static/Kinematic). */
    math::Quat     synced_rotation{};
    /** Jolt collision group: this entity, or the Dynamic ancestor carrying it. */
    entt::entity   collision_owner{entt::null};
};

// ---------------------------------------------------------------------------
// Physics tags: they let per-tick passes visit only what can have changed
// instead of every body in the world.
// ---------------------------------------------------------------------------

struct StaticBodyTag {};
struct KinematicBodyTag {};

/** @brief The owner gained or lost a CompoundPart: rebuild its shape. */
struct CompoundRebuildTag {};

/** @brief Parts of the owner moved: update its mass properties. */
struct CompoundMovedTag {};

/** @brief Static/Kinematic body with a Dynamic ancestor; never collides with it. */
struct CarriedBodyTag {};

/** @brief Has a RigidBody that still needs a Jolt body. */
struct SpawnPendingTag {};

/** @brief PhysicsBodyHandle::needs_teleport was raised. */
struct TeleportPendingTag {};

/** @brief Moved in the last fixed tick, so WorldTransform may differ from its history. */
struct MovedBodyTag {};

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

// ---------------------------------------------------------------------------
// Phase 3 WASM gameplay state component (64-byte POD synced to linear memory).
// ---------------------------------------------------------------------------

/**
 * @brief Generic 64-byte POD gameplay state owned by ECS and bulk-synced
 *        into WASM linear memory during batched system execution.
 *
 * `kind` lets WASM systems filter entities by gameplay archetype without
 * recompiling C++ (0 = untyped / matches wildcard systems).
 * Binary layout matches SkollaWasmScriptData in src/wasm/wasm_abi.h bit-for-bit.
 */
struct ScriptData {
    uint32_t kind{0};
    uint32_t flags{0};
    uint32_t u0{0};
    uint32_t u1{0};
    float    f[12]{};
};

static_assert(sizeof(ScriptData) == 64, "ScriptData must stay 64 bytes (matches SkollaWasmScriptData)");

// ---------------------------------------------------------------------------
// Phase 4 skeletal animation components (ozz-animation backend, RH Y-up).
// Plain aggregates with zero ozz header dependencies.
// ---------------------------------------------------------------------------

/** @brief One playback/blending layer on a SkinnedMesh entity. */
struct AnimationLayer {
    uint32_t clip_id{0};   /**< Loaded animation clip handle (0 = inactive layer). */
    float    time{0.0f};   /**< Current playback time in seconds. */
    float    speed{1.0f};  /**< Playback speed multiplier (negative plays in reverse). */
    float    weight{1.0f}; /**< Blend weight in [0, 1]. */
    uint8_t  loop{1};      /**< Non-zero = wrap playback time modulo clip duration. */
    uint8_t  playing{1};   /**< Non-zero = advance playback time each step. */
};

/**
 * @brief Skeletal animation state attached to a skinned Renderable entity.
 *
 * Evaluated each step by AnimationSystem (ozz-animation) to emit flattened
 * column-major SkollaBoneMatrix entries and populate SkollaRenderTransform::bone_offset,
 * bone_count, and SKOLLA_RENDER_SKINNED.
 */
struct SkinnedMesh {
    static constexpr uint32_t kMaxLayers = 4u;

    uint32_t       skeleton_id{0};         /**< Loaded skeleton handle (0 = none). */
    AnimationLayer layers[kMaxLayers]{};   /**< Up to 4 blended playback layers. */
    uint32_t       layer_count{1u};        /**< Number of active layers in [0, kMaxLayers]. */
    float          blend_threshold{0.1f};  /**< BlendingJob threshold below which rest pose blends in. */
    uint8_t        apply_inverse_bind{1};  /**< Non-zero: output model * inv_bind; 0: raw model-space joint matrix. */
};

} // namespace skolla

#endif /* SKOLLA_ENGINE_ECS_COMPONENTS_H */
