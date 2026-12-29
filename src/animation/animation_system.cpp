/**
 * @file animation_system.cpp
 * @brief ozz-animation skeletal evaluation backend (pImpl-isolated).
 */

#include "animation/animation_system.h"
#include "animation/ozz_validate.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <ozz/animation/offline/animation_builder.h>
#include <ozz/animation/offline/raw_animation.h>
#include <ozz/animation/offline/raw_skeleton.h>
#include <ozz/animation/offline/skeleton_builder.h>
#include <ozz/animation/runtime/animation.h>
#include <ozz/animation/runtime/blending_job.h>
#include <ozz/animation/runtime/local_to_model_job.h>
#include <ozz/animation/runtime/sampling_job.h>
#include <ozz/animation/runtime/skeleton.h>
#include <ozz/base/io/archive.h>
#include <ozz/base/io/stream.h>
#include <ozz/base/maths/simd_math.h>
#include <ozz/base/maths/soa_transform.h>
#include <ozz/base/memory/unique_ptr.h>
#include <ozz/base/span.h>

#include "core/log.h"
#include "core/worker_pool.h"

namespace skolla::animation {

namespace {

bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out) {
    const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
    std::ifstream file(std::filesystem::path{u8_path}, std::ios::binary | std::ios::ate);
    if (!file.is_open()) {
        return false;
    }
    const std::streampos end_pos = file.tellg();
    if (end_pos < 0) {
        return false;
    }
    const auto byte_count = static_cast<size_t>(end_pos);
    out.resize(byte_count);
    file.seekg(0, std::ios::beg);
    if (byte_count > 0 && !file.read(reinterpret_cast<char*>(out.data()),
                                     static_cast<std::streamsize>(byte_count))) {
        out.clear();
        return false;
    }
    return true;
}

bool write_file_bytes(const std::string& path, const std::vector<uint8_t>& bytes) {
    const std::u8string u8_path(reinterpret_cast<const char8_t*>(path.data()), path.size());
    std::ofstream file(std::filesystem::path{u8_path}, std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        return false;
    }
    if (!bytes.empty()) {
        file.write(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<std::streamsize>(bytes.size()));
    }
    return file.good();
}

/**
 * @brief Read-only view over an archive in memory that records short reads.
 *
 * ozz cannot report a failed read (it asserts in Debug and continues with
 * garbage in Release), so reads past the end are zero-filled, reported as
 * complete, and the archive is rejected afterwards.
 */
class CheckedReadStream final : public ozz::io::Stream {
public:
    CheckedReadStream(const uint8_t* data, size_t size) noexcept : data_(data), size_(size) {}

    bool opened() const override { return true; }

    size_t Read(void* buffer, size_t size) override {
        const size_t n = std::min(size, size_ - pos_);
        if (n > 0u) {
            std::memcpy(buffer, data_ + pos_, n);
            pos_ += n;
        }
        if (n < size) {
            std::memset(static_cast<uint8_t*>(buffer) + n, 0, size - n);
            truncated_ = true;
        }
        return size;
    }

    size_t Write(const void* /*buffer*/, size_t /*size*/) override { return 0u; }

    int Seek(int offset, Origin origin) override {
        int64_t base = 0;
        if (origin == kCurrent) base = static_cast<int64_t>(pos_);
        if (origin == kEnd) base = static_cast<int64_t>(size_);
        const int64_t target = base + offset;
        if (target < 0 || target > static_cast<int64_t>(size_)) {
            return -1;
        }
        pos_ = static_cast<size_t>(target);
        return 0;
    }

    int Tell() const override { return static_cast<int>(pos_); }
    size_t Size() const override { return size_; }

    [[nodiscard]] bool   truncated() const noexcept { return truncated_; }
    [[nodiscard]] size_t remaining() const noexcept { return size_ - pos_; }
    [[nodiscard]] const uint8_t* cursor() const noexcept { return data_ + pos_; }

private:
    const uint8_t* data_;
    size_t         size_;
    size_t         pos_{0};
    bool           truncated_{false};
};

constexpr size_t kMaxArchiveBytes = 1u << 30;

// Archive layout: endianness byte, NUL-terminated tag, uint32 version, payload.
// The element counts are checked before ozz allocates from them: a corrupt
// count would otherwise drive a huge allocation that ozz does not check. The
// key data is checked after loading (validate_animation_data).
bool plausible_skeleton_archive(CheckedReadStream& stream, ozz::io::IArchive& archive) {
    const int start = stream.Tell();
    stream.Seek(static_cast<int>(sizeof("ozz-skeleton")), ozz::io::Stream::kCurrent);
    uint32_t version = 0u;
    int32_t num_joints = 0;
    int32_t chars_count = 0;
    archive >> version;
    archive >> num_joints;
    archive >> chars_count;
    bool ok = !stream.truncated() && version == 2u && num_joints > 0 &&
              num_joints <= ozz::animation::Skeleton::kMaxJoints && chars_count >= num_joints &&
              static_cast<size_t>(chars_count) <= stream.remaining();
    if (ok) {
        // ozz walks the name block with strlen: it must hold a NUL per joint.
        const uint8_t* chars = stream.cursor();
        const auto terminators = std::count(chars, chars + chars_count, uint8_t{0});
        ok = terminators >= num_joints && chars[chars_count - 1] == 0u;
    }
    stream.Seek(start, ozz::io::Stream::kSet);
    return ok;
}

bool plausible_animation_archive(CheckedReadStream& stream, ozz::io::IArchive& archive) {
    const int start = stream.Tell();
    stream.Seek(static_cast<int>(sizeof("ozz-animation")), ozz::io::Stream::kCurrent);
    uint32_t version = 0u;
    float duration = 0.0f;
    uint32_t num_tracks = 0u;
    archive >> version;
    archive >> duration;
    archive >> num_tracks;
    bool ok = version == 7u && std::isfinite(duration) && duration > 0.0f && num_tracks > 0u &&
              num_tracks <= static_cast<uint32_t>(ozz::animation::Skeleton::kMaxJoints);
    // name length, timepoints, T/R/S keys, and 3 x (iframe entries, iframe desc).
    for (int i = 0; ok && i < 11; ++i) {
        uint32_t count = 0u;
        archive >> count;
        // Timepoints and T/R/S keys (1..4) always exist in a built clip, and
        // timepoints are addressed by 16-bit indices.
        ok = static_cast<size_t>(count) <= stream.Size() && (i < 1 || i > 4 || count > 0u) &&
             (i != 1 || count <= 0xFFFFu);
    }
    ok = ok && !stream.truncated();
    stream.Seek(start, ozz::io::Stream::kSet);
    return ok;
}

/** @brief ozz asserts (and produces garbage in Release) on a bad rest pose. */
bool valid_rest_poses(const ozz::animation::Skeleton& skeleton) noexcept {
    for (const ozz::math::SoaTransform& pose : skeleton.joint_rest_poses()) {
        const ozz::math::SimdFloat4 values[] = {
            pose.translation.x, pose.translation.y, pose.translation.z,
            pose.scale.x,       pose.scale.y,       pose.scale.z};
        for (const ozz::math::SimdFloat4& v : values) {
            float lanes[4];
            ozz::math::StorePtrU(v, lanes);
            for (const float f : lanes) {
                if (!std::isfinite(f)) return false;
            }
        }
        float x[4], y[4], z[4], w[4];
        ozz::math::StorePtrU(pose.rotation.x, x);
        ozz::math::StorePtrU(pose.rotation.y, y);
        ozz::math::StorePtrU(pose.rotation.z, z);
        ozz::math::StorePtrU(pose.rotation.w, w);
        for (int i = 0; i < 4; ++i) {
            const float length_sq = x[i] * x[i] + y[i] * y[i] + z[i] * z[i] + w[i] * w[i];
            if (!(std::fabs(length_sq - 1.0f) < 1e-3f)) return false;
        }
    }
    return true;
}

// Optional block appended after a skeleton archive whose authoring joint order
// differs from ozz's depth-first order. Plain ozz loaders ignore it.
constexpr char kJointOrderMagic[4] = {'M', 'J', 'O', 'R'};

void append_le(std::vector<uint8_t>& out, uint32_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) {
        out.push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

uint32_t read_le(const uint8_t* p, int bytes) noexcept {
    uint32_t value = 0u;
    for (int i = 0; i < bytes; ++i) {
        value |= static_cast<uint32_t>(p[i]) << (8 * i);
    }
    return value;
}

/** @return false if the block is present but invalid. */
bool read_joint_order(const CheckedReadStream& stream, int num_joints,
                      std::vector<uint16_t>& out) {
    const uint8_t* p = stream.cursor();
    const size_t prefix = std::min<size_t>(stream.remaining(), 4u);
    if (prefix == 0u || std::memcmp(p, kJointOrderMagic, prefix) != 0) {
        return true; // a plain ozz archive
    }
    if (stream.remaining() < 8u) {
        return false;
    }
    const uint32_t count = read_le(p + 4, 4);
    if (count != static_cast<uint32_t>(num_joints) || stream.remaining() < 8u + 2u * size_t{count}) {
        return false;
    }
    std::vector<uint8_t> seen(count, 0u);
    out.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t v = read_le(p + 8u + 2u * size_t{i}, 2);
        if (v >= count || seen[v] != 0u) {
            return false;
        }
        seen[v] = 1u;
        out[i] = static_cast<uint16_t>(v);
    }
    return true;
}

ozz::math::Float4x4 skolla_to_ozz_mat4(const SkollaBoneMatrix& m) noexcept {
    ozz::math::Float4x4 out;
    out.cols[0] = ozz::math::simd_float4::LoadPtr(&m.m[0]);
    out.cols[1] = ozz::math::simd_float4::LoadPtr(&m.m[4]);
    out.cols[2] = ozz::math::simd_float4::LoadPtr(&m.m[8]);
    out.cols[3] = ozz::math::simd_float4::LoadPtr(&m.m[12]);
    return out;
}

void ozz_to_meta_mat4(const ozz::math::Float4x4& in, SkollaBoneMatrix& out) noexcept {
    ozz::math::StorePtr(in.cols[0], &out.m[0]);
    ozz::math::StorePtr(in.cols[1], &out.m[4]);
    ozz::math::StorePtr(in.cols[2], &out.m[8]);
    ozz::math::StorePtr(in.cols[3], &out.m[12]);
}

bool compute_rest_inverse_binds(const ozz::animation::Skeleton& skeleton,
                                std::vector<ozz::math::Float4x4>& out_inv_binds) {
    const int num_joints = skeleton.num_joints();
    out_inv_binds.resize(static_cast<size_t>(num_joints), ozz::math::Float4x4::identity());
    if (num_joints == 0) {
        return true;
    }

    std::vector<ozz::math::Float4x4> rest_models(static_cast<size_t>(num_joints));
    ozz::animation::LocalToModelJob ltm_job;
    ltm_job.skeleton = &skeleton;
    ltm_job.input = skeleton.joint_rest_poses();
    ltm_job.output = ozz::make_span(rest_models);
    if (!ltm_job.Run()) {
        return false;
    }

    for (int i = 0; i < num_joints; ++i) {
        ozz::math::SimdInt4 invertible{};
        const ozz::math::Float4x4 inv = ozz::math::Invert(rest_models[static_cast<size_t>(i)], &invertible);
        out_inv_binds[static_cast<size_t>(i)] =
            ozz::math::AreAllTrue1(invertible) ? inv : ozz::math::Float4x4::identity();
    }
    return true;
}

float compute_playback_ratio(float time, float duration, bool loop) noexcept {
    if (!(duration > 0.0f) || !std::isfinite(time)) {
        return 0.0f;
    }
    float t = time;
    if (loop) {
        t = std::fmod(t, duration);
        if (t < 0.0f) {
            t += duration;
        }
    } else {
        t = std::clamp(t, 0.0f, duration);
    }
    return std::clamp(t / duration, 0.0f, 1.0f);
}

bool is_finite_mat4(const SkollaBoneMatrix& m) noexcept {
    for (float v : m.m) {
        if (!std::isfinite(v)) {
            return false;
        }
    }
    return true;
}

} // namespace

struct AnimationSystem::Impl {
    struct LoadedSkeleton {
        ozz::unique_ptr<ozz::animation::Skeleton> skeleton;
        std::vector<ozz::math::Float4x4>          inverse_bind_matrices; // per ozz joint
        // ozz joint j was authored as joint ozz_to_authoring[j]; empty = same order.
        std::vector<uint16_t>                     ozz_to_authoring;
        std::vector<uint16_t>                     bones; // emitted bone i = ozz joint bones[i]
    };

    struct LoadedAnimation {
        ozz::unique_ptr<ozz::animation::Animation> animation;
        bool ozz_ordered{true}; // false: built from a desc without a skeleton
    };

    struct EntitySamplingState {
        std::array<ozz::animation::SamplingJob::Context, SkinnedMesh::kMaxLayers> contexts;
    };

    struct ActiveLayer {
        const ozz::animation::Animation* anim = nullptr;
        float ratio = 0.0f;
        float weight = 0.0f;
        uint32_t slot = 0u;
    };

    struct Rig {
        const LoadedSkeleton* skeleton = nullptr;
        EntitySamplingState*  state = nullptr; // null without active layers
        std::array<ActiveLayer, SkinnedMesh::kMaxLayers> layers{};
        uint32_t layer_count = 0u;
        float    blend_threshold = 0.1f;
        bool     apply_inverse_bind = true;
        uint32_t offset = 0u;
    };

    /** @brief Per-thread evaluation buffers, sized before evaluation starts. */
    struct Scratch {
        std::array<std::vector<ozz::math::SoaTransform>, SkinnedMesh::kMaxLayers> layer_locals;
        std::vector<ozz::math::SoaTransform> blended_locals;
        std::vector<ozz::math::Float4x4>     model_matrices;
    };

    /** @brief Below this many joints a fork/join costs more than it saves. */
    static constexpr uint32_t kParallelMinJoints = 1024u;

    uint32_t next_skeleton_id{1};
    uint32_t next_animation_id{1};

    std::unordered_map<uint32_t, LoadedSkeleton>        skeletons;
    std::unordered_map<uint32_t, LoadedAnimation>       animations;
    std::unordered_map<entt::entity, EntitySamplingState> entity_contexts;
    std::unordered_set<uint64_t>                        warned_pairs; // skeleton<<32 | clip

    // Reused across frames (zero steady-state allocations).
    std::vector<Rig>            rigs;
    uint32_t                    rig_joints{0};
    std::vector<Scratch>        scratch;
    std::shared_ptr<WorkerPool> pool;
    bool                        pool_requested{false};
    SkollaBoneMatrix*             output{nullptr};

    AnimationStats stats{};

    uint32_t alloc_skeleton_id() noexcept {
        uint32_t id = next_skeleton_id++;
        if (id == 0u) {
            id = next_skeleton_id++;
        }
        return id;
    }

    uint32_t alloc_animation_id() noexcept {
        uint32_t id = next_animation_id++;
        if (id == 0u) {
            id = next_animation_id++;
        }
        return id;
    }

    /**
     * @param ozz_to_authoring  Empty if authored depth-first.
     * @param custom_inv_binds  Per ozz joint, or null to derive from the rest pose.
     */
    uint32_t register_skeleton(ozz::unique_ptr<ozz::animation::Skeleton> skel,
                               const std::vector<ozz::math::Float4x4>* custom_inv_binds,
                               std::vector<uint16_t> ozz_to_authoring) {
        if (!skel || skel->num_joints() <= 0) {
            SKOLLA_LOG_ERROR("animation: cannot register empty or null skeleton");
            return 0u;
        }
        const size_t n = static_cast<size_t>(skel->num_joints());
        LoadedSkeleton entry;
        if (custom_inv_binds != nullptr && custom_inv_binds->size() == n) {
            entry.inverse_bind_matrices = *custom_inv_binds;
        } else if (!compute_rest_inverse_binds(*skel, entry.inverse_bind_matrices)) {
            SKOLLA_LOG_ERROR("animation: failed to compute rest-pose inverse bind matrices");
            return 0u;
        }

        // Emit bones in authoring order.
        entry.bones.resize(n);
        bool identity = true;
        for (size_t j = 0; j < n; ++j) {
            const size_t a = ozz_to_authoring.empty() ? j : ozz_to_authoring[j];
            entry.bones[a] = static_cast<uint16_t>(j);
            identity = identity && a == j;
        }
        if (!identity) {
            entry.ozz_to_authoring = std::move(ozz_to_authoring);
        }

        entry.skeleton = std::move(skel);
        const uint32_t id = alloc_skeleton_id();
        skeletons.emplace(id, std::move(entry));
        stats.skeletons_loaded = static_cast<uint32_t>(skeletons.size());
        return id;
    }

    uint32_t register_animation(ozz::unique_ptr<ozz::animation::Animation> anim, bool ozz_ordered) {
        if (!anim || anim->num_tracks() <= 0) {
            SKOLLA_LOG_ERROR("animation: cannot register empty or null animation clip");
            return 0u;
        }
        LoadedAnimation entry;
        entry.animation = std::move(anim);
        entry.ozz_ordered = ozz_ordered;
        const uint32_t id = alloc_animation_id();
        animations.emplace(id, std::move(entry));
        stats.animations_loaded = static_cast<uint32_t>(animations.size());
        return id;
    }

    static bool compatible(const LoadedSkeleton& s, const LoadedAnimation& a) noexcept {
        return a.animation->num_tracks() == s.skeleton->num_joints() &&
               (a.ozz_ordered || s.ozz_to_authoring.empty());
    }

    static bool evaluate(const Rig& rig, Scratch& scratch, SkollaBoneMatrix* out) noexcept;
    static void evaluate_task(void* context, uint32_t index, uint32_t thread_index) noexcept;
};

bool AnimationSystem::Impl::evaluate(const Rig& rig, Scratch& scratch,
                                     SkollaBoneMatrix* out) noexcept {
    const ozz::animation::Skeleton& skeleton = *rig.skeleton->skeleton;
    const size_t num_joints = static_cast<size_t>(skeleton.num_joints());
    const size_t num_soa = static_cast<size_t>(skeleton.num_soa_joints());

    ozz::span<const ozz::math::SoaTransform> local_pose = skeleton.joint_rest_poses();

    const auto sample = [&](uint32_t i) {
        ozz::animation::SamplingJob job;
        job.animation = rig.layers[i].anim;
        job.context = &rig.state->contexts[rig.layers[i].slot];
        job.ratio = rig.layers[i].ratio;
        job.output = ozz::span<ozz::math::SoaTransform>(scratch.layer_locals[i].data(), num_soa);
        return job.Run();
    };

    if (rig.layer_count == 1u && rig.layers[0].weight >= rig.blend_threshold) {
        // BlendingJob normalises weights, so a lone layer at or above the
        // threshold is just the sampled clip.
        if (!sample(0u)) {
            return false;
        }
        local_pose = ozz::span<const ozz::math::SoaTransform>(scratch.layer_locals[0].data(), num_soa);
    } else if (rig.layer_count > 0u) {
        std::array<ozz::animation::BlendingJob::Layer, SkinnedMesh::kMaxLayers> blend_layers{};
        for (uint32_t i = 0; i < rig.layer_count; ++i) {
            if (!sample(i)) {
                return false;
            }
            blend_layers[i].transform =
                ozz::span<const ozz::math::SoaTransform>(scratch.layer_locals[i].data(), num_soa);
            blend_layers[i].weight = rig.layers[i].weight;
        }

        ozz::animation::BlendingJob blend_job;
        blend_job.threshold = rig.blend_threshold;
        blend_job.layers = ozz::span<const ozz::animation::BlendingJob::Layer>(
            blend_layers.data(), rig.layer_count);
        blend_job.rest_pose = skeleton.joint_rest_poses();
        blend_job.output = ozz::span<ozz::math::SoaTransform>(scratch.blended_locals.data(), num_soa);
        if (!blend_job.Run()) {
            return false;
        }
        local_pose = ozz::span<const ozz::math::SoaTransform>(scratch.blended_locals.data(), num_soa);
    }

    ozz::animation::LocalToModelJob ltm_job;
    ltm_job.skeleton = &skeleton;
    ltm_job.input = local_pose;
    ltm_job.output = ozz::span<ozz::math::Float4x4>(scratch.model_matrices.data(), num_joints);
    if (!ltm_job.Run()) {
        return false;
    }

    const auto& inv_binds = rig.skeleton->inverse_bind_matrices;
    const auto& bones = rig.skeleton->bones;
    for (size_t i = 0; i < bones.size(); ++i) {
        const size_t j = bones[i];
        const ozz::math::Float4x4 final_mat = rig.apply_inverse_bind
                                                  ? (scratch.model_matrices[j] * inv_binds[j])
                                                  : scratch.model_matrices[j];
        ozz_to_meta_mat4(final_mat, out[i]);
    }
    return true;
}

void AnimationSystem::Impl::evaluate_task(void* context, uint32_t index,
                                          uint32_t thread_index) noexcept {
    Impl& self = *static_cast<Impl*>(context);
    const Rig& rig = self.rigs[index];
    SkollaBoneMatrix* out = self.output + rig.offset;
    if (!evaluate(rig, self.scratch[thread_index], out)) {
        // Cannot happen with validated inputs; never leave stale matrices.
        for (size_t i = 0; i < rig.skeleton->bones.size(); ++i) {
            ozz_to_meta_mat4(ozz::math::Float4x4::identity(), out[i]);
        }
    }
}

AnimationSystem::AnimationSystem() : impl_(std::make_unique<Impl>()) {}
AnimationSystem::~AnimationSystem() = default;

uint32_t AnimationSystem::load_skeleton_file(const std::string& path) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, bytes)) {
        SKOLLA_LOG_ERROR("animation: failed to read skeleton file '%s'", path.c_str());
        return 0u;
    }
    const uint32_t id = load_skeleton_memory(bytes.data(), bytes.size());
    if (id == 0u) {
        SKOLLA_LOG_ERROR("animation: invalid .ozz skeleton archive '%s'", path.c_str());
    }
    return id;
}

uint32_t AnimationSystem::load_skeleton_memory(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u || size > kMaxArchiveBytes) {
        SKOLLA_LOG_ERROR("animation: empty or oversized skeleton archive buffer");
        return 0u;
    }
    CheckedReadStream stream(data, size);
    ozz::io::IArchive archive(&stream);
    if (!archive.TestTag<ozz::animation::Skeleton>()) {
        SKOLLA_LOG_ERROR("animation: buffer does not contain a valid ozz Skeleton tag");
        return 0u;
    }
    if (!plausible_skeleton_archive(stream, archive)) {
        SKOLLA_LOG_ERROR("animation: truncated, corrupt, or unsupported skeleton archive");
        return 0u;
    }
    auto skel = ozz::make_unique<ozz::animation::Skeleton>();
    archive >> *skel;
    if (stream.truncated() || skel->num_joints() <= 0) {
        SKOLLA_LOG_ERROR("animation: truncated or empty skeleton archive");
        return 0u;
    }
    // LocalToModelJob relies on parents preceding their children.
    for (int i = 0; i < skel->num_joints(); ++i) {
        const int parent = skel->joint_parents()[static_cast<size_t>(i)];
        if (parent != ozz::animation::Skeleton::kNoParent && (parent < 0 || parent >= i)) {
            SKOLLA_LOG_ERROR("animation: corrupt joint hierarchy in skeleton archive");
            return 0u;
        }
    }
    if (!valid_rest_poses(*skel)) {
        SKOLLA_LOG_ERROR("animation: corrupt rest pose in skeleton archive");
        return 0u;
    }
    std::vector<uint16_t> order;
    if (!read_joint_order(stream, skel->num_joints(), order)) {
        SKOLLA_LOG_ERROR("animation: corrupt joint order block in skeleton archive");
        return 0u;
    }
    return impl_->register_skeleton(std::move(skel), nullptr, std::move(order));
}

uint32_t AnimationSystem::create_skeleton(const SkeletonDesc& desc) {
    if (desc.joints.empty()) {
        SKOLLA_LOG_ERROR("animation: SkeletonDesc has no joints");
        return 0u;
    }
    const size_t n = desc.joints.size();
    if (n > static_cast<size_t>(ozz::animation::Skeleton::kMaxJoints)) {
        SKOLLA_LOG_ERROR("animation: skeleton joint count %zu exceeds ozz max (%d)",
                       n, ozz::animation::Skeleton::kMaxJoints);
        return 0u;
    }
    if (!desc.inverse_bind_matrices.empty() && desc.inverse_bind_matrices.size() != n) {
        SKOLLA_LOG_ERROR("animation: inverse_bind_matrices size (%zu) != joint count (%zu)",
                       desc.inverse_bind_matrices.size(), n);
        return 0u;
    }

    // Validate parent indices and build children adjacency lists.
    std::vector<std::vector<size_t>> children(n);
    std::vector<size_t> roots;
    for (size_t i = 0; i < n; ++i) {
        if (!math::is_finite(desc.joints[i].rest_pose)) {
            SKOLLA_LOG_ERROR("animation: non-finite rest_pose on joint %zu", i);
            return 0u;
        }
        const int32_t p = desc.joints[i].parent_index;
        if (p < -1 || p >= static_cast<int32_t>(n) || p == static_cast<int32_t>(i)) {
            SKOLLA_LOG_ERROR("animation: invalid parent_index %d on joint %zu", p, i);
            return 0u;
        }
        if (p < 0) {
            roots.push_back(i);
        } else {
            children[static_cast<size_t>(p)].push_back(i);
        }
    }
    if (roots.empty()) {
        SKOLLA_LOG_ERROR("animation: skeleton has no root joints (cycle detected)");
        return 0u;
    }

    // Build RawSkeleton tree in depth-first pre-order, tracking the exact
    // mapping from ozz joint index -> desc joint index (also catches cycles).
    std::vector<uint8_t> visited(n, 0u);
    std::vector<size_t> ozz_to_desc;
    ozz_to_desc.reserve(n);

    auto build_joint = [&](auto& self, size_t idx, ozz::animation::offline::RawSkeleton::Joint& out) -> bool {
        if (visited[idx] != 0u) {
            return false;
        }
        visited[idx] = 1u;
        ozz_to_desc.push_back(idx);

        const JointDesc& src = desc.joints[idx];
        const math::Quat q = math::quat_normalize(src.rest_pose.rotation);
        out.name = src.name.empty() ? ("joint_" + std::to_string(idx)).c_str() : src.name.c_str();
        out.transform.translation = ozz::math::Float3(src.rest_pose.position.x,
                                                      src.rest_pose.position.y,
                                                      src.rest_pose.position.z);
        out.transform.rotation = ozz::math::Quaternion(q.x, q.y, q.z, q.w);
        out.transform.scale = ozz::math::Float3(src.rest_pose.scale.x,
                                                src.rest_pose.scale.y,
                                                src.rest_pose.scale.z);

        out.children.resize(children[idx].size());
        for (size_t c = 0; c < children[idx].size(); ++c) {
            if (!self(self, children[idx][c], out.children[c])) {
                return false;
            }
        }
        return true;
    };

    ozz::animation::offline::RawSkeleton raw_skel;
    raw_skel.roots.resize(roots.size());
    for (size_t r = 0; r < roots.size(); ++r) {
        if (!build_joint(build_joint, roots[r], raw_skel.roots[r])) {
            SKOLLA_LOG_ERROR("animation: cycle detected while building skeleton hierarchy");
            return 0u;
        }
    }
    if (ozz_to_desc.size() != n || !raw_skel.Validate()) {
        SKOLLA_LOG_ERROR("animation: skeleton hierarchy is disconnected or invalid");
        return 0u;
    }

    ozz::animation::offline::SkeletonBuilder builder;
    ozz::unique_ptr<ozz::animation::Skeleton> runtime_skel = builder(raw_skel);
    if (!runtime_skel || runtime_skel->num_joints() != static_cast<int>(n)) {
        SKOLLA_LOG_ERROR("animation: ozz SkeletonBuilder failed");
        return 0u;
    }

    std::vector<uint16_t> ozz_to_authoring(n);
    for (size_t j = 0; j < n; ++j) {
        ozz_to_authoring[j] = static_cast<uint16_t>(ozz_to_desc[j]);
    }

    std::vector<ozz::math::Float4x4> custom_inv_binds;
    if (!desc.inverse_bind_matrices.empty()) {
        custom_inv_binds.resize(n);
        for (size_t ozz_idx = 0; ozz_idx < n; ++ozz_idx) {
            const SkollaBoneMatrix& m = desc.inverse_bind_matrices[ozz_to_desc[ozz_idx]];
            if (!is_finite_mat4(m)) {
                SKOLLA_LOG_ERROR("animation: non-finite inverse_bind_matrix at joint %zu",
                               ozz_to_desc[ozz_idx]);
                return 0u;
            }
            custom_inv_binds[ozz_idx] = skolla_to_ozz_mat4(m);
        }
    }

    return impl_->register_skeleton(std::move(runtime_skel),
                                    custom_inv_binds.empty() ? nullptr : &custom_inv_binds,
                                    std::move(ozz_to_authoring));
}

bool AnimationSystem::serialize_skeleton(uint32_t skeleton_id,
                                         std::vector<uint8_t>& out_bytes) const {
    const auto it = impl_->skeletons.find(skeleton_id);
    if (it == impl_->skeletons.end() || !it->second.skeleton) {
        return false;
    }
    ozz::io::MemoryStream stream;
    ozz::io::OArchive archive(&stream);
    archive << *it->second.skeleton;
    const size_t size = stream.Size();
    out_bytes.resize(size);
    stream.Seek(0, ozz::io::Stream::kSet);
    if (stream.Read(out_bytes.data(), size) != size) {
        return false;
    }
    const std::vector<uint16_t>& order = it->second.ozz_to_authoring;
    if (!order.empty()) {
        out_bytes.insert(out_bytes.end(), kJointOrderMagic, kJointOrderMagic + 4);
        append_le(out_bytes, static_cast<uint32_t>(order.size()), 4);
        for (const uint16_t joint : order) {
            append_le(out_bytes, joint, 2);
        }
    }
    return true;
}

bool AnimationSystem::save_skeleton_file(uint32_t skeleton_id, const std::string& path) const {
    std::vector<uint8_t> bytes;
    if (!serialize_skeleton(skeleton_id, bytes)) {
        return false;
    }
    return write_file_bytes(path, bytes);
}

bool AnimationSystem::set_inverse_bind_matrices(uint32_t skeleton_id,
                                                const SkollaBoneMatrix* matrices, uint32_t count) {
    const auto it = impl_->skeletons.find(skeleton_id);
    if (it == impl_->skeletons.end() || !it->second.skeleton) {
        SKOLLA_LOG_WARN("animation: set_inverse_bind_matrices on unknown skeleton %u", skeleton_id);
        return false;
    }
    Impl::LoadedSkeleton& skel = it->second;
    if (matrices == nullptr || count != static_cast<uint32_t>(skel.bones.size())) {
        SKOLLA_LOG_WARN("animation: inverse_bind count %u does not match skeleton %u bones (%zu)",
                      count, skeleton_id, skel.bones.size());
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (!is_finite_mat4(matrices[i])) {
            SKOLLA_LOG_WARN("animation: rejected non-finite inverse_bind matrix %u", i);
            return false;
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        skel.inverse_bind_matrices[skel.bones[i]] = skolla_to_ozz_mat4(matrices[i]);
    }
    return true;
}

bool AnimationSystem::set_bone_order(uint32_t skeleton_id,
                                     const std::vector<std::string>& joint_names) {
    const auto it = impl_->skeletons.find(skeleton_id);
    if (it == impl_->skeletons.end() || !it->second.skeleton || joint_names.empty()) {
        SKOLLA_LOG_WARN("animation: set_bone_order needs a loaded skeleton (%u) and joint names",
                      skeleton_id);
        return false;
    }
    const auto names = it->second.skeleton->joint_names();
    std::unordered_map<std::string, uint16_t> by_name;
    for (size_t j = 0; j < names.size(); ++j) {
        by_name.emplace(names[j], static_cast<uint16_t>(j));
    }
    std::vector<uint16_t> bones;
    bones.reserve(joint_names.size());
    std::vector<uint8_t> used(names.size(), 0u);
    for (const std::string& name : joint_names) {
        const auto found = by_name.find(name);
        if (found == by_name.end() || used[found->second] != 0u) {
            SKOLLA_LOG_WARN("animation: unknown or repeated joint '%s' in bone order of skeleton %u",
                          name.c_str(), skeleton_id);
            return false;
        }
        used[found->second] = 1u;
        bones.push_back(found->second);
    }
    it->second.bones = std::move(bones);
    return true;
}

bool AnimationSystem::unload_skeleton(uint32_t skeleton_id) {
    const bool removed = impl_->skeletons.erase(skeleton_id) > 0u;
    impl_->stats.skeletons_loaded = static_cast<uint32_t>(impl_->skeletons.size());
    impl_->rigs.clear();
    return removed;
}

uint32_t AnimationSystem::load_animation_file(const std::string& path) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, bytes)) {
        SKOLLA_LOG_ERROR("animation: failed to read animation file '%s'", path.c_str());
        return 0u;
    }
    const uint32_t id = load_animation_memory(bytes.data(), bytes.size());
    if (id == 0u) {
        SKOLLA_LOG_ERROR("animation: invalid .ozz animation archive '%s'", path.c_str());
    }
    return id;
}

uint32_t AnimationSystem::load_animation_memory(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u || size > kMaxArchiveBytes) {
        SKOLLA_LOG_ERROR("animation: empty or oversized animation archive buffer");
        return 0u;
    }
    CheckedReadStream stream(data, size);
    ozz::io::IArchive archive(&stream);
    if (!archive.TestTag<ozz::animation::Animation>()) {
        SKOLLA_LOG_ERROR("animation: buffer does not contain a valid ozz Animation tag");
        return 0u;
    }
    if (!plausible_animation_archive(stream, archive)) {
        SKOLLA_LOG_ERROR("animation: truncated, corrupt, or unsupported animation archive");
        return 0u;
    }
    auto anim = ozz::make_unique<ozz::animation::Animation>();
    archive >> *anim;
    if (stream.truncated() || anim->num_tracks() <= 0) {
        SKOLLA_LOG_ERROR("animation: truncated or empty animation archive");
        return 0u;
    }
    if (!validate_animation_data(*anim)) {
        SKOLLA_LOG_ERROR("animation: corrupt key data in animation archive");
        return 0u;
    }
    return impl_->register_animation(std::move(anim), true);
}

uint32_t AnimationSystem::create_animation(const AnimationClipDesc& desc) {
    if (desc.tracks.empty() || !std::isfinite(desc.duration) || !(desc.duration > 0.0f)) {
        SKOLLA_LOG_ERROR("animation: invalid AnimationClipDesc (tracks=%zu, duration=%f)",
                       desc.tracks.size(), static_cast<double>(desc.duration));
        return 0u;
    }
    if (desc.tracks.size() > static_cast<size_t>(ozz::animation::Skeleton::kMaxJoints)) {
        SKOLLA_LOG_ERROR("animation: track count %zu exceeds ozz max (%d)",
                       desc.tracks.size(), ozz::animation::Skeleton::kMaxJoints);
        return 0u;
    }

    const std::vector<uint16_t>* order = nullptr; // null or empty: tracks already depth-first
    if (desc.skeleton_id != 0u) {
        const auto skel = impl_->skeletons.find(desc.skeleton_id);
        if (skel == impl_->skeletons.end() ||
            static_cast<size_t>(skel->second.skeleton->num_joints()) != desc.tracks.size()) {
            SKOLLA_LOG_ERROR("animation: AnimationClipDesc skeleton %u is unknown or does not have "
                           "%zu joints", desc.skeleton_id, desc.tracks.size());
            return 0u;
        }
        order = &skel->second.ozz_to_authoring;
    }

    ozz::animation::offline::RawAnimation raw_anim;
    raw_anim.name = desc.name.c_str();
    raw_anim.duration = desc.duration;
    raw_anim.tracks.resize(desc.tracks.size());

    for (size_t j = 0; j < desc.tracks.size(); ++j) {
        const size_t t = (order != nullptr && !order->empty()) ? (*order)[j] : j;
        const JointTrackDesc& src = desc.tracks[t];
        auto& dst = raw_anim.tracks[j];

        dst.translations.reserve(src.translations.size());
        for (const Vec3Key& k : src.translations) {
            if (!std::isfinite(k.time) || !math::is_finite(k.value)) {
                SKOLLA_LOG_ERROR("animation: non-finite translation key on track %zu", t);
                return 0u;
            }
            dst.translations.push_back(ozz::animation::offline::RawAnimation::TranslationKey{
                k.time, ozz::math::Float3(k.value.x, k.value.y, k.value.z)});
        }

        dst.rotations.reserve(src.rotations.size());
        for (const QuatKey& k : src.rotations) {
            if (!std::isfinite(k.time) || !math::is_finite(k.value)) {
                SKOLLA_LOG_ERROR("animation: non-finite rotation key on track %zu", t);
                return 0u;
            }
            const math::Quat q = math::quat_normalize(k.value);
            dst.rotations.push_back(ozz::animation::offline::RawAnimation::RotationKey{
                k.time, ozz::math::Quaternion(q.x, q.y, q.z, q.w)});
        }

        dst.scales.reserve(src.scales.size());
        for (const Vec3Key& k : src.scales) {
            if (!std::isfinite(k.time) || !math::is_finite(k.value)) {
                SKOLLA_LOG_ERROR("animation: non-finite scale key on track %zu", t);
                return 0u;
            }
            dst.scales.push_back(ozz::animation::offline::RawAnimation::ScaleKey{
                k.time, ozz::math::Float3(k.value.x, k.value.y, k.value.z)});
        }
    }

    if (!raw_anim.Validate()) {
        SKOLLA_LOG_ERROR("animation: RawAnimation failed ozz validation (check key timestamps in [0, duration])");
        return 0u;
    }

    ozz::animation::offline::AnimationBuilder builder;
    ozz::unique_ptr<ozz::animation::Animation> runtime_anim = builder(raw_anim);
    if (!runtime_anim) {
        SKOLLA_LOG_ERROR("animation: ozz AnimationBuilder failed");
        return 0u;
    }
    return impl_->register_animation(std::move(runtime_anim), desc.skeleton_id != 0u);
}

bool AnimationSystem::serialize_animation(uint32_t clip_id,
                                          std::vector<uint8_t>& out_bytes) const {
    const auto it = impl_->animations.find(clip_id);
    if (it == impl_->animations.end() || !it->second.animation) {
        return false;
    }
    ozz::io::MemoryStream stream;
    ozz::io::OArchive archive(&stream);
    archive << *it->second.animation;
    const size_t size = stream.Size();
    out_bytes.resize(size);
    stream.Seek(0, ozz::io::Stream::kSet);
    return stream.Read(out_bytes.data(), size) == size;
}

bool AnimationSystem::save_animation_file(uint32_t clip_id, const std::string& path) const {
    std::vector<uint8_t> bytes;
    if (!serialize_animation(clip_id, bytes)) {
        return false;
    }
    return write_file_bytes(path, bytes);
}

bool AnimationSystem::unload_animation(uint32_t clip_id) {
    const bool removed = impl_->animations.erase(clip_id) > 0u;
    impl_->stats.animations_loaded = static_cast<uint32_t>(impl_->animations.size());
    if (removed) {
        // SamplingJob::Context identifies its clip by address, which a later
        // clip can reuse: it would then sample the old clip's cached keys.
        for (auto& [entity, state] : impl_->entity_contexts) {
            for (auto& context : state.contexts) {
                context.Invalidate();
            }
        }
        impl_->rigs.clear();
    }
    return removed;
}

void AnimationSystem::reserve_ids_from(const AnimationSystem& other) noexcept {
    impl_->next_skeleton_id = other.impl_->next_skeleton_id;
    impl_->next_animation_id = other.impl_->next_animation_id;
}

void AnimationSystem::absorb(AnimationSystem&& staged) {
    impl_->skeletons.merge(staged.impl_->skeletons);
    impl_->animations.merge(staged.impl_->animations);
    impl_->next_skeleton_id = std::max(impl_->next_skeleton_id, staged.impl_->next_skeleton_id);
    impl_->next_animation_id = std::max(impl_->next_animation_id, staged.impl_->next_animation_id);
    impl_->stats.skeletons_loaded = static_cast<uint32_t>(impl_->skeletons.size());
    impl_->stats.animations_loaded = static_cast<uint32_t>(impl_->animations.size());
}

uint32_t AnimationSystem::skeleton_joint_count(uint32_t skeleton_id) const noexcept {
    const auto it = impl_->skeletons.find(skeleton_id);
    if (it == impl_->skeletons.end() || !it->second.skeleton) {
        return 0u;
    }
    return static_cast<uint32_t>(it->second.skeleton->num_joints());
}

uint32_t AnimationSystem::skeleton_bone_count(uint32_t skeleton_id) const noexcept {
    const auto it = impl_->skeletons.find(skeleton_id);
    if (it == impl_->skeletons.end()) {
        return 0u;
    }
    return static_cast<uint32_t>(it->second.bones.size());
}

bool AnimationSystem::is_compatible(uint32_t skeleton_id, uint32_t clip_id) const noexcept {
    const auto skel = impl_->skeletons.find(skeleton_id);
    const auto anim = impl_->animations.find(clip_id);
    return skel != impl_->skeletons.end() && anim != impl_->animations.end() &&
           Impl::compatible(skel->second, anim->second);
}

float AnimationSystem::animation_duration(uint32_t clip_id) const noexcept {
    const auto it = impl_->animations.find(clip_id);
    if (it == impl_->animations.end() || !it->second.animation) {
        return 0.0f;
    }
    return it->second.animation->duration();
}

uint32_t AnimationSystem::animation_track_count(uint32_t clip_id) const noexcept {
    const auto it = impl_->animations.find(clip_id);
    if (it == impl_->animations.end() || !it->second.animation) {
        return 0u;
    }
    return static_cast<uint32_t>(it->second.animation->num_tracks());
}

bool AnimationSystem::empty() const noexcept {
    return impl_->skeletons.empty() && impl_->animations.empty();
}

AnimationStats AnimationSystem::stats() const noexcept {
    return impl_->stats;
}

void AnimationSystem::advance(entt::registry& registry, float delta_time) {
    impl_->stats.last_evaluated_rigs = 0u;
    impl_->stats.last_bones_written = 0u;

    auto view = registry.view<SkinnedMesh>();
    for (const entt::entity e : view) {
        SkinnedMesh& skinned = view.get<SkinnedMesh>(e);
        const uint32_t count = std::min(skinned.layer_count, SkinnedMesh::kMaxLayers);
        for (uint32_t k = 0; k < count; ++k) {
            AnimationLayer& layer = skinned.layers[k];
            if (layer.playing == 0u || layer.clip_id == 0u) {
                continue;
            }
            const auto anim_it = impl_->animations.find(layer.clip_id);
            if (anim_it == impl_->animations.end() || !anim_it->second.animation) {
                continue;
            }
            const float dur = anim_it->second.animation->duration();
            if (!std::isfinite(layer.time)) {
                layer.time = 0.0f;
            }
            if (!std::isfinite(layer.speed)) {
                continue;
            }
            layer.time += delta_time * layer.speed;
            if (dur > 0.0f) {
                if (layer.loop != 0u) {
                    layer.time = std::fmod(layer.time, dur);
                    if (layer.time < 0.0f) {
                        layer.time += dur;
                    }
                } else {
                    layer.time = std::clamp(layer.time, 0.0f, dur);
                }
            } else {
                layer.time = 0.0f;
            }
        }
    }
}

void AnimationSystem::begin_rigs() noexcept {
    impl_->rigs.clear();
    impl_->rig_joints = 0u;
}

uint32_t AnimationSystem::queue_rig(entt::entity entity, const SkinnedMesh& skinned,
                                    uint32_t& bone_count) {
    bone_count = 0u;
    if (skinned.skeleton_id == 0u) {
        return kNoRig;
    }
    const auto skel_it = impl_->skeletons.find(skinned.skeleton_id);
    if (skel_it == impl_->skeletons.end() || !skel_it->second.skeleton ||
        skel_it->second.bones.empty()) {
        return kNoRig;
    }

    Impl::Rig rig;
    rig.skeleton = &skel_it->second;
    rig.apply_inverse_bind = skinned.apply_inverse_bind != 0u;
    rig.blend_threshold = std::isfinite(skinned.blend_threshold)
                              ? std::clamp(skinned.blend_threshold, 0.0f, 1.0f)
                              : 0.1f;
    const int num_joints = rig.skeleton->skeleton->num_joints();

    const uint32_t layer_count = std::min(skinned.layer_count, SkinnedMesh::kMaxLayers);
    for (uint32_t k = 0; k < layer_count; ++k) {
        const AnimationLayer& layer = skinned.layers[k];
        if (layer.clip_id == 0u || !std::isfinite(layer.weight) || !(layer.weight > 0.0f)) {
            continue;
        }
        const auto anim_it = impl_->animations.find(layer.clip_id);
        if (anim_it == impl_->animations.end() || !anim_it->second.animation) {
            continue;
        }
        if (!Impl::compatible(*rig.skeleton, anim_it->second)) {
            const uint64_t pair =
                (static_cast<uint64_t>(skinned.skeleton_id) << 32u) | layer.clip_id;
            if (impl_->warned_pairs.insert(pair).second) {
                SKOLLA_LOG_WARN("animation: clip %u cannot drive skeleton %u (%d tracks, %d joints%s); "
                              "layer skipped",
                              layer.clip_id, skinned.skeleton_id,
                              anim_it->second.animation->num_tracks(), num_joints,
                              anim_it->second.ozz_ordered
                                  ? ""
                                  : "; set AnimationClipDesc::skeleton_id to map its joint order");
            }
            continue;
        }
        const ozz::animation::Animation& anim = *anim_it->second.animation;
        rig.layers[rig.layer_count++] = Impl::ActiveLayer{
            &anim,
            compute_playback_ratio(layer.time, anim.duration(), layer.loop != 0u),
            std::clamp(layer.weight, 0.0f, 1.0f),
            k,
        };
    }

    // Everything that allocates happens here, on the calling thread.
    if (rig.layer_count > 0u) {
        rig.state = &impl_->entity_contexts[entity];
        for (uint32_t i = 0; i < rig.layer_count; ++i) {
            auto& context = rig.state->contexts[rig.layers[i].slot];
            if (context.max_tracks() < num_joints) {
                context.Resize(num_joints);
            }
        }
    }

    impl_->rigs.push_back(rig);
    impl_->rig_joints += static_cast<uint32_t>(num_joints);
    bone_count = static_cast<uint32_t>(rig.skeleton->bones.size());
    return static_cast<uint32_t>(impl_->rigs.size() - 1u);
}

void AnimationSystem::set_rig_offset(uint32_t rig, uint32_t offset) noexcept {
    if (rig < impl_->rigs.size()) {
        impl_->rigs[rig].offset = offset;
    }
}

void AnimationSystem::evaluate_rigs(SkollaBoneMatrix* bones) {
    if (impl_->rigs.empty() || bones == nullptr) {
        return;
    }
    impl_->output = bones;

    const bool parallel =
        impl_->rigs.size() > 1u && impl_->rig_joints >= Impl::kParallelMinJoints;
    if (parallel && !impl_->pool_requested) {
        impl_->pool = WorkerPool::acquire();
        impl_->pool_requested = true;
    }
    const uint32_t threads = impl_->pool ? impl_->pool->thread_count() : 1u;

    size_t max_joints = 0u;
    size_t max_soa = 0u;
    for (const Impl::Rig& rig : impl_->rigs) {
        max_joints = std::max(max_joints, static_cast<size_t>(rig.skeleton->skeleton->num_joints()));
        max_soa = std::max(max_soa, static_cast<size_t>(rig.skeleton->skeleton->num_soa_joints()));
    }
    // Every thread gets full-size buffers: which rig it picks varies per frame.
    if (impl_->scratch.size() < threads) {
        impl_->scratch.resize(threads);
    }
    for (Impl::Scratch& s : impl_->scratch) {
        for (auto& locals : s.layer_locals) {
            if (locals.size() < max_soa) locals.resize(max_soa);
        }
        if (s.blended_locals.size() < max_soa) s.blended_locals.resize(max_soa);
        if (s.model_matrices.size() < max_joints) s.model_matrices.resize(max_joints);
    }

    const uint32_t count = static_cast<uint32_t>(impl_->rigs.size());
    if (!(parallel && impl_->pool &&
          impl_->pool->try_run(count, 4u, &Impl::evaluate_task, impl_.get()))) {
        for (uint32_t i = 0; i < count; ++i) {
            Impl::evaluate_task(impl_.get(), i, 0u);
        }
    }

    for (const Impl::Rig& rig : impl_->rigs) {
        const uint32_t written = static_cast<uint32_t>(rig.skeleton->bones.size());
        ++impl_->stats.last_evaluated_rigs;
        impl_->stats.last_bones_written += written;
        ++impl_->stats.total_rigs_evaluated;
        impl_->stats.total_bones_written += written;
    }
    impl_->output = nullptr;
}

bool AnimationSystem::evaluate_entity(entt::entity entity, const SkinnedMesh& skinned,
                                      std::vector<SkollaBoneMatrix>& out_bones,
                                      uint32_t& out_bone_offset, uint32_t& out_bone_count) {
    out_bone_offset = 0u;
    begin_rigs();
    const uint32_t rig = queue_rig(entity, skinned, out_bone_count);
    if (rig == kNoRig) {
        return false;
    }
    out_bone_offset = static_cast<uint32_t>(out_bones.size());
    out_bones.resize(out_bones.size() + out_bone_count);
    set_rig_offset(rig, out_bone_offset);
    evaluate_rigs(out_bones.data());
    return true;
}

void AnimationSystem::on_entity_destroyed(entt::entity entity) noexcept {
    impl_->entity_contexts.erase(entity);
}

} // namespace skolla::animation
