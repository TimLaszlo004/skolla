/**
 * @file animation_system.h
 * @brief Headless skeletal animation evaluator backed by ozz-animation behind pImpl.
 *
 * ZERO ozz-animation headers are included here so EnTT/ECS/engine/test
 * translation units stay completely decoupled from ozz internals.
 *
 * Canonical Coordinate System:
 *  - Right-Handed, Y-up, meters, forward -Z, CCW positive rotations (matches
 *    ozz-animation and glTF 2.0 natively; zero coordinate conversion required).
 *  - Outputs flattened column-major 4x4 MetaBoneMatrix arrays (64 B, 16 B
 *    aligned) directly into SnapshotManager::FrameBuffer::bone_matrices.
 */

#ifndef META_ENGINE_ANIMATION_ANIMATION_SYSTEM_H
#define META_ENGINE_ANIMATION_ANIMATION_SYSTEM_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <entt/entt.hpp>

#include "core/math.h"
#include "ecs/components.h"
#include "meta_engine/meta_engine_c_api.h"

namespace meta::animation {

/** @brief Authoring descriptor for one joint when building a skeleton programmatically. */
struct JointDesc {
    std::string name;
    int32_t     parent_index{-1}; /**< -1 for root joint(s); parent must precede child. */
    math::TRS   rest_pose{};
};

/** @brief Authoring descriptor for building a runtime ozz Skeleton. */
struct SkeletonDesc {
    std::vector<JointDesc>      joints;
    std::vector<MetaBoneMatrix> inverse_bind_matrices; /**< Optional; if empty, computed from rest pose. */
};

/** @brief Translation or scale keyframe for procedural animation building. */
struct Vec3Key {
    float      time = 0.0f;
    math::Vec3 value{};
};

/** @brief Rotation keyframe (unit quaternion) for procedural animation building. */
struct QuatKey {
    float      time = 0.0f;
    math::Quat value{};
};

/** @brief Per-joint animation track (indexed by skeleton joint order). */
struct JointTrackDesc {
    std::vector<Vec3Key> translations;
    std::vector<QuatKey> rotations;
    std::vector<Vec3Key> scales;
};

/** @brief Authoring descriptor for building a runtime ozz Animation clip. */
struct AnimationClipDesc {
    std::string                 name;
    float                       duration = 1.0f;
    std::vector<JointTrackDesc> tracks;
};

/** @brief Diagnostic counters exposed by AnimationSystem. */
struct AnimationStats {
    uint32_t skeletons_loaded = 0;
    uint32_t animations_loaded = 0;
    uint32_t last_evaluated_rigs = 0;
    uint32_t last_bones_written = 0;
    uint64_t total_rigs_evaluated = 0;
    uint64_t total_bones_written = 0;
};

/**
 * @brief Owns loaded ozz Skeletons, Animation clips, inverse-bind matrices,
 *        and per-entity reusable SamplingJob contexts & scratch buffers.
 *
 * @note Thread-safety: all mutating and evaluation methods run on the
 *       simulation thread only. Independent across MetaEngine instances.
 */
class AnimationSystem {
public:
    AnimationSystem();
    ~AnimationSystem();

    AnimationSystem(const AnimationSystem&) = delete;
    AnimationSystem& operator=(const AnimationSystem&) = delete;

    // ---- Skeleton & clip asset lifecycle ----

    /** @brief Loads a binary .ozz Skeleton archive from disk. Returns handle (>0) or 0 on failure. */
    uint32_t load_skeleton_file(const std::string& path);

    /** @brief Loads a binary .ozz Skeleton archive from memory. Returns handle (>0) or 0 on failure. */
    uint32_t load_skeleton_memory(const uint8_t* data, size_t size);

    /** @brief Builds a runtime ozz Skeleton from a SkeletonDesc. Returns handle (>0) or 0 on failure. */
    uint32_t create_skeleton(const SkeletonDesc& desc);

    /** @brief Serializes a loaded skeleton into a binary .ozz archive buffer. */
    bool serialize_skeleton(uint32_t skeleton_id, std::vector<uint8_t>& out_bytes) const;

    /** @brief Saves a loaded skeleton to a binary .ozz file on disk. */
    bool save_skeleton_file(uint32_t skeleton_id, const std::string& path) const;

    /** @brief Overrides inverse-bind matrices for a skeleton (count must match joint count). */
    bool set_inverse_bind_matrices(uint32_t skeleton_id, const MetaBoneMatrix* matrices,
                                   uint32_t count);

    /** @brief Unloads a skeleton handle. Returns true if it existed. */
    bool unload_skeleton(uint32_t skeleton_id);

    /** @brief Loads a binary .ozz Animation archive from disk. Returns handle (>0) or 0 on failure. */
    uint32_t load_animation_file(const std::string& path);

    /** @brief Loads a binary .ozz Animation archive from memory. Returns handle (>0) or 0 on failure. */
    uint32_t load_animation_memory(const uint8_t* data, size_t size);

    /** @brief Builds a runtime ozz Animation clip from an AnimationClipDesc. Returns handle (>0) or 0 on failure. */
    uint32_t create_animation(const AnimationClipDesc& desc);

    /** @brief Serializes a loaded animation clip into a binary .ozz archive buffer. */
    bool serialize_animation(uint32_t clip_id, std::vector<uint8_t>& out_bytes) const;

    /** @brief Saves a loaded animation clip to a binary .ozz file on disk. */
    bool save_animation_file(uint32_t clip_id, const std::string& path) const;

    /** @brief Unloads an animation clip handle. Returns true if it existed. */
    bool unload_animation(uint32_t clip_id);

    // ---- Queries ----

    [[nodiscard]] uint32_t skeleton_joint_count(uint32_t skeleton_id) const noexcept;
    [[nodiscard]] float    animation_duration(uint32_t clip_id) const noexcept;
    [[nodiscard]] uint32_t animation_track_count(uint32_t clip_id) const noexcept;
    [[nodiscard]] bool     empty() const noexcept;
    [[nodiscard]] AnimationStats stats() const noexcept;

    // ---- Per-frame evaluation (simulation thread) ----

    /**
     * @brief Advances playback clocks on every SkinnedMesh entity in `registry`.
     *        Resets per-frame evaluation counters.
     */
    void advance(entt::registry& registry, float delta_time);

    /**
     * @brief Evaluates one visible SkinnedMesh entity, appending its flattened
     *        column-major MetaBoneMatrix array to `out_bones`.
     *
     * @param entity          ECS entity (keys the cached ozz SamplingJob::Context).
     * @param skinned         Entity's SkinnedMesh component.
     * @param out_bones       Destination FrameBuffer::bone_matrices vector.
     * @param out_bone_offset Receives start index into `out_bones` (0 on failure).
     * @param out_bone_count  Receives bone count written (0 on failure).
     * @return true if valid bone matrices were appended, false otherwise.
     */
    bool evaluate_entity(entt::entity entity, const SkinnedMesh& skinned,
                         std::vector<MetaBoneMatrix>& out_bones,
                         uint32_t& out_bone_offset, uint32_t& out_bone_count);

    /** @brief Releases cached sampling contexts for a destroyed/unskinned entity. */
    void on_entity_destroyed(entt::entity entity) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace meta::animation

#endif /* META_ENGINE_ANIMATION_ANIMATION_SYSTEM_H */
