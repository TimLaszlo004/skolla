/**
 * @file physics_world.h
 * @brief Headless Jolt Physics backend completely encapsulated behind pImpl.
 *
 * ZERO Jolt headers are included here so EnTT/ECS/engine/test translation
 * units stay decoupled from Jolt internals and compile cleanly under strict
 * warning flags.
 *
 * Canonical Coordinate System:
 *  - Right-Handed, Y-up, meters, forward -Z (matches Jolt Physics natively;
 *    zero coordinate conversion needed inside the physics boundary).
 */

#ifndef META_ENGINE_PHYSICS_PHYSICS_WORLD_H
#define META_ENGINE_PHYSICS_PHYSICS_WORLD_H

#include <cstdint>
#include <memory>

#include <entt/entt.hpp>

#include "core/math.h"

namespace meta::physics {

/** @brief Tuning parameters for a PhysicsWorld instance. */
struct PhysicsWorldConfig {
    uint32_t max_bodies = 16384u;
    uint32_t max_body_pairs = 16384u;
    uint32_t max_contact_constraints = 8192u;
    uint32_t temp_allocator_bytes = 10u * 1024u * 1024u; /**< Pre-allocated scratch (zero steady-state allocs). */
    uint32_t worker_threads = 2u;                       /**< 0 = single-threaded job system. */
    uint32_t collision_steps = 1u;                      /**< Sub-collision iterations per fixed step. */
    math::Vec3 gravity{0.0f, -9.81f, 0.0f};             /**< Canonical RH Y-up gravity (m/s^2). */
};

/** @brief Diagnostic counters exposed by PhysicsWorld. */
struct PhysicsStats {
    uint32_t body_count = 0;
    uint32_t active_body_count = 0;
    uint64_t contacts_added = 0;
    uint64_t contacts_persisted = 0;
    uint64_t contacts_removed = 0;
    uint64_t temp_allocator_fallbacks = 0;
};

/**
 * @brief Owns a Jolt PhysicsSystem, temp allocator, job system, and layers.
 *
 * @note Thread-safety: all mutating methods run on the simulation thread only.
 *       Global Jolt Factory/Type registration is process-wide ref-counted and
 *       thread-safe across multiple PhysicsWorld instances.
 */
class PhysicsWorld {
public:
    explicit PhysicsWorld(const PhysicsWorldConfig& config = {});
    ~PhysicsWorld();

    PhysicsWorld(const PhysicsWorld&) = delete;
    PhysicsWorld& operator=(const PhysicsWorld&) = delete;

    /**
     * @brief Spawns Jolt bodies for any ECS entities that have RigidBody +
     *        Collider + WorldTransform but no PhysicsBodyHandle yet.
     *
     * Dynamic and Kinematic entities also receive an initial PrevWorldTransform
     * matching their spawn WorldTransform so they never interpolate from origin.
     *
     * @return Number of bodies created in this pass.
     */
    uint32_t sync_spawns(entt::registry& registry);

    /**
     * @brief Copies each Kinematic body's current Jolt pose into its
     *        PrevWorldTransform right before MoveKinematic advances it.
     */
    void snapshot_kinematic_prev_transforms(entt::registry& registry) const;

    /**
     * @brief Snaps pending teleports (needs_teleport) and Static bodies whose
     *        WorldTransform changed into Jolt, without interpolation.
     */
    void apply_pose_changes(entt::registry& registry);

    /**
     * @brief Classifies Kinematic motion since the last call, made either
     *        inside a fixed tick (interpolated) or between ticks (rendered at
     *        the current WorldTransform, see PhysicsBodyHandle::frame_driven).
     */
    void track_kinematic_motion(entt::registry& registry, bool inside_fixed_tick) const;

    /**
     * @brief EnTT -> Jolt pre-step sync: spawns pending bodies, applies
     *        pose changes, drives Kinematic targets via MoveKinematic(fixed_dt),
     *        and optimizes the broadphase after large spawns.
     */
    void sync_from_ecs(entt::registry& registry, float fixed_dt);

    /**
     * @brief Advances Jolt Physics by one fixed step (e.g. 1/60 s).
     */
    void step(float fixed_dt);

    /**
     * @brief Jolt -> EnTT post-step sync: writes simulated poses and velocities
     *        of Dynamic bodies into WorldTransform (and LocalTransform of
     *        roots) and RigidBody, plus Kinematic velocities. Call
     *        hierarchy::update_world_transforms() afterwards.
     */
    void sync_to_ecs(entt::registry& registry);

    /**
     * @brief Removes and destroys a single body by its raw Jolt BodyID and
     *        wakes its neighbours. Safe to call with kInvalidBodyId (no-op).
     */
    void destroy_body(uint32_t body_id_raw) noexcept;

    /** @brief Applies an instantaneous linear impulse (N*s, kg*m/s) in world space. */
    void apply_impulse(uint32_t body_id_raw, const math::Vec3& impulse) noexcept;

    /** @brief Applies a continuous world-space force (N) for the next step. */
    void apply_force(uint32_t body_id_raw, const math::Vec3& force) noexcept;

    /** @brief Directly sets linear velocity (m/s) and wakes the body. */
    void set_linear_velocity(uint32_t body_id_raw, const math::Vec3& velocity) noexcept;

    /**
     * @brief Immediately snaps a body's world position & rotation in Jolt and
     *        wakes bodies around both the old and the new location.
     */
    void set_body_transform(uint32_t body_id_raw, const math::Vec3& position,
                            const math::Quat& rotation) noexcept;

    /** @brief Updates world gravity (m/s^2, RH Y-up) and wakes all bodies if it changed. */
    void set_gravity(const math::Vec3& gravity) noexcept;

    /** @brief Returns current world gravity (m/s^2, RH Y-up). */
    [[nodiscard]] math::Vec3 gravity() const noexcept;

    /** @brief Returns live body and contact counters. */
    [[nodiscard]] PhysicsStats stats() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace meta::physics

#endif /* META_ENGINE_PHYSICS_PHYSICS_WORLD_H */
