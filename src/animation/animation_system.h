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
 *  - Outputs flattened column-major 4x4 SkollaBoneMatrix arrays (64 B, 16 B
 *    aligned) directly into SnapshotManager::FrameBuffer::bone_matrices.
 */

#ifndef SKOLLA_ENGINE_ANIMATION_ANIMATION_SYSTEM_H
#define SKOLLA_ENGINE_ANIMATION_ANIMATION_SYSTEM_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <entt/entt.hpp>

#include "core/math.h"
#include "ecs/components.h"
#include "skolla_engine/skolla_engine_c_api.h"

namespace skolla::animation {

/** @brief Authoring descriptor for one joint when building a skeleton programmatically. */
struct JointDesc {
    std::string name;
    int32_t     parent_index{-1}; /**< -1 for root joint(s); parent must precede child. */
    math::TRS   rest_pose{};
};

/**
 * @brief Authoring descriptor for building a runtime ozz Skeleton.
 *
 * Emitted bone matrices and clip tracks follow the order of `joints`, whatever
 * order ozz stores them in internally.
 */
struct SkeletonDesc {
    std::vector<JointDesc>      joints;
    std::vector<SkollaBoneMatrix> inverse_bind_matrices; /**< Optional; if empty, computed from rest pose. */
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
    /**
     * Skeleton whose joint order `tracks` follow. Required when that skeleton's
     * joints are not listed depth-first (such a clip is otherwise rejected);
     * 0 means the tracks are already depth-first.
     */
    uint32_t                    skeleton_id = 0;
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
 *       simulation thread only. Independent across SkollaEngine instances.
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

    /**
     * @brief Overrides inverse-bind matrices for a skeleton, given in emitted
     *        bone order (count must equal skeleton_bone_count()).
     */
    bool set_inverse_bind_matrices(uint32_t skeleton_id, const SkollaBoneMatrix* matrices,
                                   uint32_t count);

    /**
     * @brief Selects which joints are emitted and in what order, so bone matrices
     *        line up with a mesh's bone array (e.g. a glTF skin's joint list).
     * @param joint_names  One entry per emitted bone; unlisted joints are still
     *                     evaluated but not emitted.
     * @return false (order unchanged) on an unknown or repeated name.
     */
    bool set_bone_order(uint32_t skeleton_id, const std::vector<std::string>& joint_names);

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

    // ---- Additive loading ----

    /** @brief Makes this (empty) system hand out ids that cannot collide with `other`'s. */
    void reserve_ids_from(const AnimationSystem& other) noexcept;

    /** @brief Moves every asset of `staged` (see reserve_ids_from) into this system. */
    void absorb(AnimationSystem&& staged);

    // ---- Queries ----

    [[nodiscard]] uint32_t skeleton_joint_count(uint32_t skeleton_id) const noexcept;
    /** @brief Number of bone matrices emitted per instance (see set_bone_order). */
    [[nodiscard]] uint32_t skeleton_bone_count(uint32_t skeleton_id) const noexcept;
    [[nodiscard]] float    animation_duration(uint32_t clip_id) const noexcept;
    [[nodiscard]] uint32_t animation_track_count(uint32_t clip_id) const noexcept;
    /** @brief True if `clip_id` can drive `skeleton_id` (joint count and order). */
    [[nodiscard]] bool     is_compatible(uint32_t skeleton_id, uint32_t clip_id) const noexcept;
    [[nodiscard]] bool     empty() const noexcept;
    [[nodiscard]] AnimationStats stats() const noexcept;

    // ---- Per-frame evaluation (simulation thread) ----

    /**
     * @brief Advances playback clocks on every SkinnedMesh entity in `registry`.
     *        Resets per-frame evaluation counters.
     */
    void advance(entt::registry& registry, float delta_time);

    static constexpr uint32_t kNoRig = 0xFFFFFFFFu;

    /**
     * Rigs are evaluated in two phases so the caller can lay the bone buffer out
     * (contiguous per render batch) before evaluating them in parallel:
     *   begin_rigs(); queue_rig()...; set_rig_offset()...; evaluate_rigs().
     * Queued components must not be modified in between.
     */
    void begin_rigs() noexcept;

    /**
     * @brief Queues one SkinnedMesh instance.
     * @param bone_count  Receives the number of matrices it will write.
     * @return Rig index, or kNoRig if the entity has no usable skeleton.
     */
    uint32_t queue_rig(entt::entity entity, const SkinnedMesh& skinned, uint32_t& bone_count);

    /** @brief Sets where rig `rig` writes within the buffer given to evaluate_rigs(). */
    void set_rig_offset(uint32_t rig, uint32_t offset) noexcept;

    /** @brief Evaluates every queued rig, on several threads when worthwhile. */
    void evaluate_rigs(SkollaBoneMatrix* bones);

    /**
     * @brief Evaluates a single SkinnedMesh, appending its matrices to `out_bones`.
     *        Convenience wrapper over the batched calls above.
     * @return true if valid bone matrices were appended, false otherwise.
     */
    bool evaluate_entity(entt::entity entity, const SkinnedMesh& skinned,
                         std::vector<SkollaBoneMatrix>& out_bones,
                         uint32_t& out_bone_offset, uint32_t& out_bone_count);

    /** @brief Releases cached sampling contexts for a destroyed/unskinned entity. */
    void on_entity_destroyed(entt::entity entity) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace skolla::animation

#endif /* SKOLLA_ENGINE_ANIMATION_ANIMATION_SYSTEM_H */
