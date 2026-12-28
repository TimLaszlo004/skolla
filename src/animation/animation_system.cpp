/**
 * @file animation_system.cpp
 * @brief ozz-animation skeletal evaluation backend (pImpl-isolated).
 */

#include "animation/animation_system.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_map>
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

namespace meta::animation {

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

ozz::math::Float4x4 meta_to_ozz_mat4(const MetaBoneMatrix& m) noexcept {
    ozz::math::Float4x4 out;
    out.cols[0] = ozz::math::simd_float4::LoadPtr(&m.m[0]);
    out.cols[1] = ozz::math::simd_float4::LoadPtr(&m.m[4]);
    out.cols[2] = ozz::math::simd_float4::LoadPtr(&m.m[8]);
    out.cols[3] = ozz::math::simd_float4::LoadPtr(&m.m[12]);
    return out;
}

void ozz_to_meta_mat4(const ozz::math::Float4x4& in, MetaBoneMatrix& out) noexcept {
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

bool is_finite_mat4(const MetaBoneMatrix& m) noexcept {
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
        std::vector<ozz::math::Float4x4>          inverse_bind_matrices;
    };

    struct LoadedAnimation {
        ozz::unique_ptr<ozz::animation::Animation> animation;
    };

    struct EntitySamplingState {
        std::array<ozz::animation::SamplingJob::Context, SkinnedMesh::kMaxLayers> contexts;
    };

    uint32_t next_skeleton_id{1};
    uint32_t next_animation_id{1};

    std::unordered_map<uint32_t, LoadedSkeleton>        skeletons;
    std::unordered_map<uint32_t, LoadedAnimation>       animations;
    std::unordered_map<entt::entity, EntitySamplingState> entity_contexts;

    // Reusable per-frame evaluation scratch buffers (zero steady-state allocations).
    std::array<std::vector<ozz::math::SoaTransform>, SkinnedMesh::kMaxLayers> layer_locals;
    std::vector<ozz::math::SoaTransform>                                      blended_locals;
    std::vector<ozz::math::Float4x4>                                          model_matrices;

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

    uint32_t register_skeleton(ozz::unique_ptr<ozz::animation::Skeleton> skel,
                               const std::vector<ozz::math::Float4x4>* custom_inv_binds) {
        if (!skel || skel->num_joints() <= 0) {
            META_LOG_ERROR("animation: cannot register empty or null skeleton");
            return 0u;
        }
        LoadedSkeleton entry;
        if (custom_inv_binds != nullptr &&
            custom_inv_binds->size() == static_cast<size_t>(skel->num_joints())) {
            entry.inverse_bind_matrices = *custom_inv_binds;
        } else if (!compute_rest_inverse_binds(*skel, entry.inverse_bind_matrices)) {
            META_LOG_ERROR("animation: failed to compute rest-pose inverse bind matrices");
            return 0u;
        }
        entry.skeleton = std::move(skel);
        const uint32_t id = alloc_skeleton_id();
        skeletons.emplace(id, std::move(entry));
        stats.skeletons_loaded = static_cast<uint32_t>(skeletons.size());
        return id;
    }

    uint32_t register_animation(ozz::unique_ptr<ozz::animation::Animation> anim) {
        if (!anim || anim->num_tracks() <= 0) {
            META_LOG_ERROR("animation: cannot register empty or null animation clip");
            return 0u;
        }
        LoadedAnimation entry;
        entry.animation = std::move(anim);
        const uint32_t id = alloc_animation_id();
        animations.emplace(id, std::move(entry));
        stats.animations_loaded = static_cast<uint32_t>(animations.size());
        return id;
    }
};

AnimationSystem::AnimationSystem() : impl_(std::make_unique<Impl>()) {}
AnimationSystem::~AnimationSystem() = default;

uint32_t AnimationSystem::load_skeleton_file(const std::string& path) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, bytes)) {
        META_LOG_ERROR("animation: failed to read skeleton file '%s'", path.c_str());
        return 0u;
    }
    const uint32_t id = load_skeleton_memory(bytes.data(), bytes.size());
    if (id == 0u) {
        META_LOG_ERROR("animation: invalid .ozz skeleton archive '%s'", path.c_str());
    }
    return id;
}

uint32_t AnimationSystem::load_skeleton_memory(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u) {
        META_LOG_ERROR("animation: empty skeleton archive buffer");
        return 0u;
    }
    ozz::io::MemoryStream stream;
    if (stream.Write(data, size) != size) {
        META_LOG_ERROR("animation: failed to stage skeleton bytes into ozz stream");
        return 0u;
    }
    stream.Seek(0, ozz::io::Stream::kSet);
    ozz::io::IArchive archive(&stream);
    if (!archive.TestTag<ozz::animation::Skeleton>()) {
        META_LOG_ERROR("animation: buffer does not contain a valid ozz Skeleton tag");
        return 0u;
    }
    auto skel = ozz::make_unique<ozz::animation::Skeleton>();
    archive >> *skel;
    if (skel->num_joints() <= 0) {
        META_LOG_ERROR("animation: deserialized skeleton has 0 joints");
        return 0u;
    }
    return impl_->register_skeleton(std::move(skel), nullptr);
}

uint32_t AnimationSystem::create_skeleton(const SkeletonDesc& desc) {
    if (desc.joints.empty()) {
        META_LOG_ERROR("animation: SkeletonDesc has no joints");
        return 0u;
    }
    const size_t n = desc.joints.size();
    if (n > static_cast<size_t>(ozz::animation::Skeleton::kMaxJoints)) {
        META_LOG_ERROR("animation: skeleton joint count %zu exceeds ozz max (%d)",
                       n, ozz::animation::Skeleton::kMaxJoints);
        return 0u;
    }
    if (!desc.inverse_bind_matrices.empty() && desc.inverse_bind_matrices.size() != n) {
        META_LOG_ERROR("animation: inverse_bind_matrices size (%zu) != joint count (%zu)",
                       desc.inverse_bind_matrices.size(), n);
        return 0u;
    }

    // Validate parent indices and build children adjacency lists.
    std::vector<std::vector<size_t>> children(n);
    std::vector<size_t> roots;
    for (size_t i = 0; i < n; ++i) {
        if (!math::is_finite(desc.joints[i].rest_pose)) {
            META_LOG_ERROR("animation: non-finite rest_pose on joint %zu", i);
            return 0u;
        }
        const int32_t p = desc.joints[i].parent_index;
        if (p < -1 || p >= static_cast<int32_t>(n) || p == static_cast<int32_t>(i)) {
            META_LOG_ERROR("animation: invalid parent_index %d on joint %zu", p, i);
            return 0u;
        }
        if (p < 0) {
            roots.push_back(i);
        } else {
            children[static_cast<size_t>(p)].push_back(i);
        }
    }
    if (roots.empty()) {
        META_LOG_ERROR("animation: skeleton has no root joints (cycle detected)");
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
            META_LOG_ERROR("animation: cycle detected while building skeleton hierarchy");
            return 0u;
        }
    }
    if (ozz_to_desc.size() != n || !raw_skel.Validate()) {
        META_LOG_ERROR("animation: skeleton hierarchy is disconnected or invalid");
        return 0u;
    }

    ozz::animation::offline::SkeletonBuilder builder;
    ozz::unique_ptr<ozz::animation::Skeleton> runtime_skel = builder(raw_skel);
    if (!runtime_skel || runtime_skel->num_joints() != static_cast<int>(n)) {
        META_LOG_ERROR("animation: ozz SkeletonBuilder failed");
        return 0u;
    }

    std::vector<ozz::math::Float4x4> custom_inv_binds;
    if (!desc.inverse_bind_matrices.empty()) {
        custom_inv_binds.resize(n);
        for (size_t ozz_idx = 0; ozz_idx < n; ++ozz_idx) {
            const MetaBoneMatrix& m = desc.inverse_bind_matrices[ozz_to_desc[ozz_idx]];
            if (!is_finite_mat4(m)) {
                META_LOG_ERROR("animation: non-finite inverse_bind_matrix at joint %zu",
                               ozz_to_desc[ozz_idx]);
                return 0u;
            }
            custom_inv_binds[ozz_idx] = meta_to_ozz_mat4(m);
        }
        return impl_->register_skeleton(std::move(runtime_skel), &custom_inv_binds);
    }

    return impl_->register_skeleton(std::move(runtime_skel), nullptr);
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
    return stream.Read(out_bytes.data(), size) == size;
}

bool AnimationSystem::save_skeleton_file(uint32_t skeleton_id, const std::string& path) const {
    std::vector<uint8_t> bytes;
    if (!serialize_skeleton(skeleton_id, bytes)) {
        return false;
    }
    return write_file_bytes(path, bytes);
}

bool AnimationSystem::set_inverse_bind_matrices(uint32_t skeleton_id,
                                                const MetaBoneMatrix* matrices, uint32_t count) {
    const auto it = impl_->skeletons.find(skeleton_id);
    if (it == impl_->skeletons.end() || !it->second.skeleton) {
        META_LOG_WARN("animation: set_inverse_bind_matrices on unknown skeleton %u", skeleton_id);
        return false;
    }
    if (matrices == nullptr || count != static_cast<uint32_t>(it->second.skeleton->num_joints())) {
        META_LOG_WARN("animation: inverse_bind count %u does not match skeleton %u joints (%d)",
                      count, skeleton_id, it->second.skeleton->num_joints());
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (!is_finite_mat4(matrices[i])) {
            META_LOG_WARN("animation: rejected non-finite inverse_bind matrix %u", i);
            return false;
        }
    }
    it->second.inverse_bind_matrices.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
        it->second.inverse_bind_matrices[i] = meta_to_ozz_mat4(matrices[i]);
    }
    return true;
}

bool AnimationSystem::unload_skeleton(uint32_t skeleton_id) {
    const bool removed = impl_->skeletons.erase(skeleton_id) > 0u;
    impl_->stats.skeletons_loaded = static_cast<uint32_t>(impl_->skeletons.size());
    return removed;
}

uint32_t AnimationSystem::load_animation_file(const std::string& path) {
    std::vector<uint8_t> bytes;
    if (!read_file_bytes(path, bytes)) {
        META_LOG_ERROR("animation: failed to read animation file '%s'", path.c_str());
        return 0u;
    }
    const uint32_t id = load_animation_memory(bytes.data(), bytes.size());
    if (id == 0u) {
        META_LOG_ERROR("animation: invalid .ozz animation archive '%s'", path.c_str());
    }
    return id;
}

uint32_t AnimationSystem::load_animation_memory(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0u) {
        META_LOG_ERROR("animation: empty animation archive buffer");
        return 0u;
    }
    ozz::io::MemoryStream stream;
    if (stream.Write(data, size) != size) {
        META_LOG_ERROR("animation: failed to stage animation bytes into ozz stream");
        return 0u;
    }
    stream.Seek(0, ozz::io::Stream::kSet);
    ozz::io::IArchive archive(&stream);
    if (!archive.TestTag<ozz::animation::Animation>()) {
        META_LOG_ERROR("animation: buffer does not contain a valid ozz Animation tag");
        return 0u;
    }
    auto anim = ozz::make_unique<ozz::animation::Animation>();
    archive >> *anim;
    if (anim->num_tracks() <= 0) {
        META_LOG_ERROR("animation: deserialized animation has 0 tracks");
        return 0u;
    }
    return impl_->register_animation(std::move(anim));
}

uint32_t AnimationSystem::create_animation(const AnimationClipDesc& desc) {
    if (desc.tracks.empty() || !std::isfinite(desc.duration) || !(desc.duration > 0.0f)) {
        META_LOG_ERROR("animation: invalid AnimationClipDesc (tracks=%zu, duration=%f)",
                       desc.tracks.size(), static_cast<double>(desc.duration));
        return 0u;
    }
    if (desc.tracks.size() > static_cast<size_t>(ozz::animation::Skeleton::kMaxJoints)) {
        META_LOG_ERROR("animation: track count %zu exceeds ozz max (%d)",
                       desc.tracks.size(), ozz::animation::Skeleton::kMaxJoints);
        return 0u;
    }

    ozz::animation::offline::RawAnimation raw_anim;
    raw_anim.name = desc.name.c_str();
    raw_anim.duration = desc.duration;
    raw_anim.tracks.resize(desc.tracks.size());

    for (size_t t = 0; t < desc.tracks.size(); ++t) {
        const JointTrackDesc& src = desc.tracks[t];
        auto& dst = raw_anim.tracks[t];

        dst.translations.reserve(src.translations.size());
        for (const Vec3Key& k : src.translations) {
            if (!std::isfinite(k.time) || !math::is_finite(k.value)) {
                META_LOG_ERROR("animation: non-finite translation key on track %zu", t);
                return 0u;
            }
            dst.translations.push_back(ozz::animation::offline::RawAnimation::TranslationKey{
                k.time, ozz::math::Float3(k.value.x, k.value.y, k.value.z)});
        }

        dst.rotations.reserve(src.rotations.size());
        for (const QuatKey& k : src.rotations) {
            if (!std::isfinite(k.time) || !math::is_finite(k.value)) {
                META_LOG_ERROR("animation: non-finite rotation key on track %zu", t);
                return 0u;
            }
            const math::Quat q = math::quat_normalize(k.value);
            dst.rotations.push_back(ozz::animation::offline::RawAnimation::RotationKey{
                k.time, ozz::math::Quaternion(q.x, q.y, q.z, q.w)});
        }

        dst.scales.reserve(src.scales.size());
        for (const Vec3Key& k : src.scales) {
            if (!std::isfinite(k.time) || !math::is_finite(k.value)) {
                META_LOG_ERROR("animation: non-finite scale key on track %zu", t);
                return 0u;
            }
            dst.scales.push_back(ozz::animation::offline::RawAnimation::ScaleKey{
                k.time, ozz::math::Float3(k.value.x, k.value.y, k.value.z)});
        }
    }

    if (!raw_anim.Validate()) {
        META_LOG_ERROR("animation: RawAnimation failed ozz validation (check key timestamps in [0, duration])");
        return 0u;
    }

    ozz::animation::offline::AnimationBuilder builder;
    ozz::unique_ptr<ozz::animation::Animation> runtime_anim = builder(raw_anim);
    if (!runtime_anim) {
        META_LOG_ERROR("animation: ozz AnimationBuilder failed");
        return 0u;
    }
    return impl_->register_animation(std::move(runtime_anim));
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
    return removed;
}

uint32_t AnimationSystem::skeleton_joint_count(uint32_t skeleton_id) const noexcept {
    const auto it = impl_->skeletons.find(skeleton_id);
    if (it == impl_->skeletons.end() || !it->second.skeleton) {
        return 0u;
    }
    return static_cast<uint32_t>(it->second.skeleton->num_joints());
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

bool AnimationSystem::evaluate_entity(entt::entity entity, const SkinnedMesh& skinned,
                                      std::vector<MetaBoneMatrix>& out_bones,
                                      uint32_t& out_bone_offset, uint32_t& out_bone_count) {
    out_bone_offset = 0u;
    out_bone_count = 0u;

    if (skinned.skeleton_id == 0u) {
        return false;
    }
    const auto skel_it = impl_->skeletons.find(skinned.skeleton_id);
    if (skel_it == impl_->skeletons.end() || !skel_it->second.skeleton) {
        return false;
    }

    const ozz::animation::Skeleton& skeleton = *skel_it->second.skeleton;
    const int num_joints = skeleton.num_joints();
    const int num_soa_joints = skeleton.num_soa_joints();
    if (num_joints <= 0 || num_soa_joints <= 0) {
        return false;
    }

    // Collect valid active layers.
    struct ActiveLayer {
        const ozz::animation::Animation* anim = nullptr;
        float ratio = 0.0f;
        float weight = 0.0f;
        uint32_t slot = 0u;
    };
    std::array<ActiveLayer, SkinnedMesh::kMaxLayers> active{};
    uint32_t active_count = 0u;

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
        const ozz::animation::Animation& anim = *anim_it->second.animation;
        if (anim.num_tracks() != num_joints) {
            META_LOG_WARN("animation: clip %u tracks (%d) != skeleton %u joints (%d); skipping layer",
                          layer.clip_id, anim.num_tracks(), skinned.skeleton_id, num_joints);
            continue;
        }
        active[active_count++] = ActiveLayer{
            &anim,
            compute_playback_ratio(layer.time, anim.duration(), layer.loop != 0u),
            std::clamp(layer.weight, 0.0f, 1.0f),
            k,
        };
    }

    ozz::span<const ozz::math::SoaTransform> local_pose = skeleton.joint_rest_poses();

    if (active_count > 0u) {
        auto& entity_state = impl_->entity_contexts[entity];

        if (active_count == 1u && active[0].weight >= 1.0f - 1e-6f) {
            // Fast path: single full-weight clip skips BlendingJob entirely.
            auto& locals = impl_->layer_locals[0];
            locals.resize(static_cast<size_t>(num_soa_joints));
            auto& ctx = entity_state.contexts[active[0].slot];
            if (ctx.max_tracks() < num_joints) {
                ctx.Resize(num_joints);
            }

            ozz::animation::SamplingJob sampling_job;
            sampling_job.animation = active[0].anim;
            sampling_job.context = &ctx;
            sampling_job.ratio = active[0].ratio;
            sampling_job.output = ozz::make_span(locals);
            if (!sampling_job.Run()) {
                return false;
            }
            local_pose = ozz::make_span(locals);
        } else {
            // Multi-layer or partial-weight blend against the skeleton's rest pose.
            std::array<ozz::animation::BlendingJob::Layer, SkinnedMesh::kMaxLayers> blend_layers{};
            for (uint32_t i = 0; i < active_count; ++i) {
                auto& locals = impl_->layer_locals[i];
                locals.resize(static_cast<size_t>(num_soa_joints));
                auto& ctx = entity_state.contexts[active[i].slot];
                if (ctx.max_tracks() < num_joints) {
                    ctx.Resize(num_joints);
                }

                ozz::animation::SamplingJob sampling_job;
                sampling_job.animation = active[i].anim;
                sampling_job.context = &ctx;
                sampling_job.ratio = active[i].ratio;
                sampling_job.output = ozz::make_span(locals);
                if (!sampling_job.Run()) {
                    return false;
                }
                blend_layers[i].transform = ozz::make_span(locals);
                blend_layers[i].weight = active[i].weight;
            }

            impl_->blended_locals.resize(static_cast<size_t>(num_soa_joints));
            const float threshold =
                std::isfinite(skinned.blend_threshold)
                    ? std::clamp(skinned.blend_threshold, 0.0f, 1.0f)
                    : 0.1f;

            ozz::animation::BlendingJob blend_job;
            blend_job.threshold = threshold;
            blend_job.layers = ozz::span<const ozz::animation::BlendingJob::Layer>(
                blend_layers.data(), active_count);
            blend_job.rest_pose = skeleton.joint_rest_poses();
            blend_job.output = ozz::make_span(impl_->blended_locals);
            if (!blend_job.Run()) {
                return false;
            }
            local_pose = ozz::make_span(impl_->blended_locals);
        }
    }

    impl_->model_matrices.resize(static_cast<size_t>(num_joints));
    ozz::animation::LocalToModelJob ltm_job;
    ltm_job.skeleton = &skeleton;
    ltm_job.input = local_pose;
    ltm_job.output = ozz::make_span(impl_->model_matrices);
    if (!ltm_job.Run()) {
        return false;
    }

    const uint32_t start_offset = static_cast<uint32_t>(out_bones.size());
    out_bones.resize(out_bones.size() + static_cast<size_t>(num_joints));

    const auto& inv_binds = skel_it->second.inverse_bind_matrices;
    const bool apply_inv = skinned.apply_inverse_bind != 0u &&
                           inv_binds.size() == static_cast<size_t>(num_joints);

    for (int j = 0; j < num_joints; ++j) {
        const size_t idx = static_cast<size_t>(j);
        const ozz::math::Float4x4 final_mat =
            apply_inv ? (impl_->model_matrices[idx] * inv_binds[idx]) : impl_->model_matrices[idx];
        ozz_to_meta_mat4(final_mat, out_bones[start_offset + idx]);
    }

    out_bone_offset = start_offset;
    out_bone_count = static_cast<uint32_t>(num_joints);
    ++impl_->stats.last_evaluated_rigs;
    impl_->stats.last_bones_written += out_bone_count;
    ++impl_->stats.total_rigs_evaluated;
    impl_->stats.total_bones_written += out_bone_count;
    return true;
}

void AnimationSystem::on_entity_destroyed(entt::entity entity) noexcept {
    impl_->entity_contexts.erase(entity);
}

} // namespace meta::animation
