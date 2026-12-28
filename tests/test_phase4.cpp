/**
 * @file test_phase4.cpp
 * @brief Comprehensive Phase 4 test suite: ozz-animation skeletal evaluation,
 *        skinning matrix math (RH Y-up), multi-layer blending, .ozz binary
 *        archive round-trip, batch separation, zero steady-state allocations,
 *        RmlUi custom RenderInterface (vertices/indices/commands, 0xAABBGGRR
 *        color packing, draw coalescing, scissor rects, CSS transforms, glyph
 *        atlas), canonical mouse/keyboard/scroll/META_INPUT_TEXT input routing,
 *        external texture META_CMD_REGISTER_ASSET, transactional scene loading,
 *        and multi-engine + SimulationWorker TSan concurrency.
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "animation/animation_system.h"
#include "core/engine.h"
#include "core/scene_loader.h"
#include "ecs/components.h"
#include "meta_engine/meta_engine_c_api.h"
#include "meta_engine/meta_input_event.h"
#include "ui/ui_system.h"

// Track steady-state C++ heap allocations on non-sanitizer builds.
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#define META_TEST_TRACK_ALLOCS 1
namespace {
std::atomic<bool>     g_track_allocs{false};
std::atomic<uint64_t> g_alloc_count{0};
} // namespace

void* operator new(std::size_t size) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1u, std::memory_order_relaxed);
    }
    if (size == 0u) {
        size = 1u;
    }
    void* p = std::malloc(size);
    if (p == nullptr) {
        throw std::bad_alloc();
    }
    return p;
}

#if defined(__GNUC__)
#define META_TEST_NOINLINE __attribute__((noinline))
#else
#define META_TEST_NOINLINE
#endif
META_TEST_NOINLINE void operator delete(void* p) noexcept { std::free(p); }
META_TEST_NOINLINE void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#else
#define META_TEST_TRACK_ALLOCS 0
#endif

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);            \
            ++g_failures;                                                                   \
            return;                                                                         \
        }                                                                                   \
    } while (0)

#define CHECK_NEAR(a, b, eps)                                                               \
    do {                                                                                    \
        const float _a = (a);                                                               \
        const float _b = (b);                                                               \
        if (!std::isfinite(_a) || std::fabs(_a - _b) > (eps)) {                             \
            std::fprintf(stderr, "FAIL %s:%d: |%s (%.6f) - %s (%.6f)| > %.6f\n",            \
                         __FILE__, __LINE__, #a, static_cast<double>(_a),                   \
                         #b, static_cast<double>(_b), static_cast<double>(eps));            \
            ++g_failures;                                                                   \
            return;                                                                         \
        }                                                                                   \
    } while (0)

void silent_log(uint32_t /*level*/, const char* /*message*/, void* /*user_data*/) {}

MetaEngineConfig make_config(const char* project_root = nullptr, uint32_t flags = 0u) {
    MetaEngineConfig cfg{};
    cfg.abi_version = META_ENGINE_ABI_VERSION;
    cfg.struct_size = static_cast<uint32_t>(sizeof(MetaEngineConfig));
    cfg.project_root_path = project_root;
    cfg.is_compiled_mode = 0u;
    cfg.flags = flags;
    cfg.log_callback = &silent_log;
    return cfg;
}

/** @brief Transforms a 3D point (x, y, z, 1) by a column-major MetaBoneMatrix. */
meta::math::Vec3 mul_point(const MetaBoneMatrix& mat, const meta::math::Vec3& p) {
    return {
        mat.m[0] * p.x + mat.m[4] * p.y + mat.m[8]  * p.z + mat.m[12],
        mat.m[1] * p.x + mat.m[5] * p.y + mat.m[9]  * p.z + mat.m[13],
        mat.m[2] * p.x + mat.m[6] * p.y + mat.m[10] * p.z + mat.m[14],
    };
}

/** @brief Builds a simple 3-joint vertical chain: root(0,0,0) -> mid(0,1,0) -> tip(0,1,0). */
meta::animation::SkeletonDesc make_chain_skeleton_desc() {
    meta::animation::SkeletonDesc desc;
    desc.joints.push_back({"root", -1, meta::math::TRS{{0.0f, 0.0f, 0.0f}}});
    desc.joints.push_back({"mid",   0, meta::math::TRS{{0.0f, 1.0f, 0.0f}}});
    desc.joints.push_back({"tip",   1, meta::math::TRS{{0.0f, 1.0f, 0.0f}}});
    return desc;
}

/** @brief Builds a 1s clip rotating root from 0 to +90 deg CCW around +Z (RH Y-up). */
meta::animation::AnimationClipDesc make_rotate_z90_clip() {
    constexpr float kHalfPi = 1.57079632679f;
    meta::animation::AnimationClipDesc clip;
    clip.name = "rotate_z90";
    clip.duration = 1.0f;
    clip.tracks.resize(3);

    clip.tracks[0].translations = {{0.0f, {0.0f, 0.0f, 0.0f}}, {1.0f, {0.0f, 0.0f, 0.0f}}};
    clip.tracks[0].rotations = {
        {0.0f, meta::math::quat_identity()},
        {1.0f, meta::math::quat_from_axis_angle({0.0f, 0.0f, 1.0f}, kHalfPi)},
    };
    clip.tracks[0].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}, {1.0f, {1.0f, 1.0f, 1.0f}}};

    clip.tracks[1].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}, {1.0f, {0.0f, 1.0f, 0.0f}}};
    clip.tracks[1].rotations = {{0.0f, meta::math::quat_identity()}};
    clip.tracks[1].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};

    clip.tracks[2].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}, {1.0f, {0.0f, 1.0f, 0.0f}}};
    clip.tracks[2].rotations = {{0.0f, meta::math::quat_identity()}};
    clip.tracks[2].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};
    return clip;
}

/** @brief Builds a 1s clip translating root to `target_pos` (constant). */
meta::animation::AnimationClipDesc make_translate_clip(const char* name, meta::math::Vec3 pos) {
    meta::animation::AnimationClipDesc clip;
    clip.name = name;
    clip.duration = 1.0f;
    clip.tracks.resize(3);
    clip.tracks[0].translations = {{0.0f, pos}, {1.0f, pos}};
    clip.tracks[0].rotations = {{0.0f, meta::math::quat_identity()}};
    clip.tracks[0].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};
    clip.tracks[1].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}};
    clip.tracks[1].rotations = {{0.0f, meta::math::quat_identity()}};
    clip.tracks[1].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};
    clip.tracks[2].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}};
    clip.tracks[2].rotations = {{0.0f, meta::math::quat_identity()}};
    clip.tracks[2].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};
    return clip;
}

MetaInputEvent make_mouse_move(float x, float y) {
    MetaInputEvent ev{};
    ev.device_type = META_INPUT_MOUSE;
    ev.action = META_INPUT_ACTION_MOVE;
    ev.analog_x = x;
    ev.analog_y = y;
    return ev;
}

MetaInputEvent make_mouse_button(MetaMouseButton btn, MetaInputAction action) {
    MetaInputEvent ev{};
    ev.device_type = META_INPUT_MOUSE;
    ev.code = static_cast<uint32_t>(btn);
    ev.action = static_cast<uint32_t>(action);
    return ev;
}

MetaInputEvent make_mouse_scroll(float dx, float dy) {
    MetaInputEvent ev{};
    ev.device_type = META_INPUT_MOUSE;
    ev.action = META_INPUT_ACTION_SCROLL;
    ev.analog_x = dx;
    ev.analog_y = dy;
    return ev;
}

MetaInputEvent make_key(MetaKeyCode key, MetaInputAction action, uint32_t mods = 0u) {
    MetaInputEvent ev{};
    ev.device_type = META_INPUT_KEYBOARD;
    ev.code = static_cast<uint32_t>(key);
    ev.action = static_cast<uint32_t>(action);
    ev.modifiers = mods;
    return ev;
}

MetaInputEvent make_text(uint32_t codepoint) {
    MetaInputEvent ev{};
    ev.device_type = META_INPUT_TEXT;
    ev.code = codepoint;
    ev.action = META_INPUT_ACTION_PRESS;
    return ev;
}

// ---------------------------------------------------------------------------
// 1. ozz-animation: Rest Pose & Skinning Identity vs Raw Model Matrices
// ---------------------------------------------------------------------------
void test_skeleton_rest_pose_and_skinning_identity() {
    meta::MetaEngine engine(make_config());
    const uint32_t skel_id = engine.create_skeleton(make_chain_skeleton_desc());
    CHECK(skel_id != 0u);
    CHECK(engine.skeleton_joint_count(skel_id) == 3u);

    const entt::entity e = engine.create_entity(meta::math::TRS{}, 10u);
    meta::SkinnedMesh sm{};
    sm.skeleton_id = skel_id;
    sm.layer_count = 0u; // evaluate rest pose directly
    sm.apply_inverse_bind = 1u;
    CHECK(engine.attach_skinned_mesh(e, sm));

    CHECK(engine.step(0.016f) == META_OK);
    MetaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == META_OK);

    CHECK(snap.transform_count == 1u);
    CHECK(snap.batch_count == 1u);
    CHECK((snap.transforms[0].flags & META_RENDER_SKINNED) != 0u);
    CHECK((snap.batches[0].flags & META_RENDER_SKINNED) != 0u);
    CHECK(snap.transforms[0].bone_offset == 0u);
    CHECK(snap.transforms[0].bone_count == 3u);
    CHECK(snap.bone_matrix_count == 3u);
    CHECK(snap.bone_matrices != nullptr);

    // At rest pose, skinning matrix (model * inv_bind) must be Identity for every joint.
    for (uint32_t j = 0; j < 3u; ++j) {
        const MetaBoneMatrix& m = snap.bone_matrices[j];
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                const float expected = (c == r) ? 1.0f : 0.0f;
                CHECK_NEAR(m.m[c * 4 + r], expected, 1e-4f);
            }
        }
    }

    // With apply_inverse_bind = 0, raw model matrices carry joint rest positions (0, 0, 0), (0, 1, 0), (0, 2, 0).
    engine.registry().get<meta::SkinnedMesh>(e).apply_inverse_bind = 0u;
    CHECK(engine.step(0.016f) == META_OK);
    CHECK(engine.swap_and_poll(&snap) == META_OK);
    CHECK(snap.bone_matrix_count == 3u);
    CHECK_NEAR(snap.bone_matrices[0].m[13], 0.0f, 1e-4f);
    CHECK_NEAR(snap.bone_matrices[1].m[13], 1.0f, 1e-4f);
    CHECK_NEAR(snap.bone_matrices[2].m[13], 2.0f, 1e-4f);
}

// ---------------------------------------------------------------------------
// 2. ozz-animation: Sampling, RH Y-Up Rotation Math, Clamping & Looping
// ---------------------------------------------------------------------------
void test_animation_sampling_and_skinning_math() {
    meta::MetaEngine engine(make_config());
    const uint32_t skel_id = engine.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_id = engine.create_animation(make_rotate_z90_clip());
    CHECK(skel_id != 0u && clip_id != 0u);
    CHECK_NEAR(engine.animation_duration(clip_id), 1.0f, 1e-5f);

    const entt::entity e = engine.create_entity(meta::math::TRS{}, 11u);
    meta::SkinnedMesh sm{};
    sm.skeleton_id = skel_id;
    sm.layer_count = 1u;
    sm.layers[0].clip_id = clip_id;
    sm.layers[0].time = 0.0f;
    sm.layers[0].speed = 1.0f;
    sm.layers[0].weight = 1.0f;
    sm.layers[0].loop = 0u; // clamp at 1.0s
    sm.layers[0].playing = 1u;
    sm.apply_inverse_bind = 1u;
    CHECK(engine.attach_skinned_mesh(e, sm));

    // Advance 4 x 0.25s = 1.0s (step clamps dt <= 0.25s).
    for (int i = 0; i < 4; ++i) {
        CHECK(engine.step(0.25f) == META_OK);
    }
    MetaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == META_OK);
    CHECK(snap.bone_matrix_count == 3u);

    // A bind-pose vertex attached to tip joint at (0, 2, 0) rotated +90 deg CCW
    // around +Z in RH Y-up must land at (-2, 0, 0).
    const meta::math::Vec3 skinned_v = mul_point(snap.bone_matrices[2], {0.0f, 2.0f, 0.0f});
    CHECK_NEAR(skinned_v.x, -2.0f, 2e-2f);
    CHECK_NEAR(skinned_v.y,  0.0f, 2e-2f);
    CHECK_NEAR(skinned_v.z,  0.0f, 2e-2f);

    // Clamped non-looping clip stays at t=1.0s even after extra steps.
    CHECK(engine.step(0.25f) == META_OK);
    CHECK(engine.swap_and_poll(&snap) == META_OK);
    const meta::math::Vec3 clamped_v = mul_point(snap.bone_matrices[2], {0.0f, 2.0f, 0.0f});
    CHECK_NEAR(clamped_v.x, -2.0f, 2e-2f);

    // Enable looping and play backward by 0.5s -> t = 0.5s (45 deg CCW around +Z).
    auto& comp = engine.registry().get<meta::SkinnedMesh>(e);
    comp.layers[0].loop = 1u;
    comp.layers[0].speed = -1.0f;
    CHECK(engine.step(0.25f) == META_OK);
    CHECK(engine.step(0.25f) == META_OK);
    CHECK(engine.swap_and_poll(&snap) == META_OK);
    const meta::math::Vec3 mid_v = mul_point(snap.bone_matrices[2], {0.0f, 2.0f, 0.0f});
    const float expected_45 = std::sqrt(2.0f);
    CHECK_NEAR(mid_v.x, -expected_45, 2e-2f);
    CHECK_NEAR(mid_v.y,  expected_45, 2e-2f);
    CHECK_NEAR(mid_v.z,  0.0f, 2e-2f);
}

// ---------------------------------------------------------------------------
// 3. ozz-animation: Multi-Layer Blending (BlendingJob)
// ---------------------------------------------------------------------------
void test_animation_multi_layer_blending() {
    meta::MetaEngine engine(make_config());
    const uint32_t skel_id = engine.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_x = engine.create_animation(make_translate_clip("move_x", {2.0f, 0.0f, 0.0f}));
    const uint32_t clip_z = engine.create_animation(make_translate_clip("move_z", {0.0f, 0.0f, 2.0f}));
    CHECK(skel_id != 0u && clip_x != 0u && clip_z != 0u);

    const entt::entity e = engine.create_entity(meta::math::TRS{}, 12u);
    meta::SkinnedMesh sm{};
    sm.skeleton_id = skel_id;
    sm.layer_count = 2u;
    sm.layers[0] = {clip_x, 0.5f, 0.0f, 0.5f, 1u, 0u};
    sm.layers[1] = {clip_z, 0.5f, 0.0f, 0.5f, 1u, 0u};
    sm.apply_inverse_bind = 0u;
    CHECK(engine.attach_skinned_mesh(e, sm));

    CHECK(engine.step(0.016f) == META_OK);
    MetaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == META_OK);
    CHECK(snap.bone_matrix_count == 3u);

    // 50% (+2,0,0) + 50% (0,0,+2) = (+1, 0, +1).
    CHECK_NEAR(snap.bone_matrices[0].m[12], 1.0f, 1e-3f);
    CHECK_NEAR(snap.bone_matrices[0].m[13], 0.0f, 1e-3f);
    CHECK_NEAR(snap.bone_matrices[0].m[14], 1.0f, 1e-3f);
    // Tip is 2m above root.
    CHECK_NEAR(snap.bone_matrices[2].m[12], 1.0f, 1e-3f);
    CHECK_NEAR(snap.bone_matrices[2].m[13], 2.0f, 1e-3f);
    CHECK_NEAR(snap.bone_matrices[2].m[14], 1.0f, 1e-3f);
}

// ---------------------------------------------------------------------------
// 4. ozz-animation: Multi-Entity Flattening, Batch Separation & Destroy Cleanup
// ---------------------------------------------------------------------------
void test_multiple_skinned_entities_and_batch_separation() {
    meta::MetaEngine engine(make_config());
    const uint32_t skel3 = engine.create_skeleton(make_chain_skeleton_desc());

    meta::animation::SkeletonDesc desc2;
    desc2.joints.push_back({"base", -1, meta::math::TRS{}});
    desc2.joints.push_back({"head",  0, meta::math::TRS{{0.0f, 0.5f, 0.0f}}});
    const uint32_t skel2 = engine.create_skeleton(desc2);
    CHECK(skel3 != 0u && skel2 != 0u);

    // Same asset_id = 50: one rigid, two skinned (one hidden), one skinned with 2-joint rig.
    const entt::entity rigid = engine.create_entity(meta::math::TRS{}, 50u);
    const entt::entity skinned_a = engine.create_entity(meta::math::TRS{{1.0f, 0.0f, 0.0f}}, 50u);
    const entt::entity skinned_b = engine.create_entity(meta::math::TRS{{2.0f, 0.0f, 0.0f}}, 50u);
    const entt::entity skinned_hidden = engine.create_entity(
        meta::math::TRS{{3.0f, 0.0f, 0.0f}}, 50u, meta::render_flags::kCastShadows); // not visible

    meta::SkinnedMesh sm3{};
    sm3.skeleton_id = skel3;
    sm3.layer_count = 0u;
    meta::SkinnedMesh sm2{};
    sm2.skeleton_id = skel2;
    sm2.layer_count = 0u;
    CHECK(engine.attach_skinned_mesh(skinned_a, sm3));
    CHECK(engine.attach_skinned_mesh(skinned_b, sm2));
    CHECK(engine.attach_skinned_mesh(skinned_hidden, sm3));
    (void)rigid;

    CHECK(engine.step(0.016f) == META_OK);
    MetaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == META_OK);

    // 3 visible transforms: 1 unskinned batch + 1 skinned batch (2 skinned instances).
    CHECK(snap.transform_count == 3u);
    CHECK(snap.batch_count == 2u);
    CHECK(snap.bone_matrix_count == 5u); // 3 + 2 (hidden emitted 0)

    uint32_t rigid_batches = 0u;
    uint32_t skinned_batches = 0u;
    for (uint32_t b = 0; b < snap.batch_count; ++b) {
        const MetaRenderBatch& batch = snap.batches[b];
        CHECK(batch.asset_id == 50u);
        if ((batch.flags & META_RENDER_SKINNED) != 0u) {
            ++skinned_batches;
            CHECK(batch.transform_count == 2u);
        } else {
            ++rigid_batches;
            CHECK(batch.transform_count == 1u);
        }
    }
    CHECK(rigid_batches == 1u && skinned_batches == 1u);

    // Verify non-overlapping bone slices within [0, bone_matrix_count).
    std::vector<uint8_t> covered(snap.bone_matrix_count, 0u);
    for (uint32_t i = 0; i < snap.transform_count; ++i) {
        const MetaRenderTransform& t = snap.transforms[i];
        if ((t.flags & META_RENDER_SKINNED) != 0u) {
            CHECK(t.bone_count == 2u || t.bone_count == 3u);
            CHECK(t.bone_offset + t.bone_count <= snap.bone_matrix_count);
            for (uint32_t j = 0; j < t.bone_count; ++j) {
                CHECK(covered[t.bone_offset + j] == 0u);
                covered[t.bone_offset + j] = 1u;
            }
        } else {
            CHECK(t.bone_offset == 0u && t.bone_count == 0u);
        }
    }
    for (uint8_t c : covered) {
        CHECK(c == 1u);
    }

    // Destroying skinned_a cleans up its context and drops its 3 bones on next step.
    engine.destroy_entity(skinned_a);
    CHECK(engine.step(0.016f) == META_OK);
    CHECK(engine.swap_and_poll(&snap) == META_OK);
    CHECK(snap.bone_matrix_count == 2u);
}

// ---------------------------------------------------------------------------
// 5. ozz-animation: .ozz Binary Archive Round-Trip & Invalid Input Guards
// ---------------------------------------------------------------------------
void test_ozz_binary_archive_roundtrip_and_invalid_inputs() {
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "meta_engine_phase4_ozz_test";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);
    const std::string skel_path = (tmp_dir / "rig.ozz").string();
    const std::string anim_path = (tmp_dir / "rot.ozz").string();

    {
        meta::MetaEngine writer(make_config());
        const uint32_t s = writer.create_skeleton(make_chain_skeleton_desc());
        const uint32_t a = writer.create_animation(make_rotate_z90_clip());
        CHECK(s != 0u && a != 0u);
        CHECK(writer.save_skeleton_file(s, skel_path));
        CHECK(writer.save_animation_file(a, anim_path));
    }

    meta::MetaEngine reader(make_config());
    const uint32_t s_loaded = reader.load_skeleton_file(skel_path);
    const uint32_t a_loaded = reader.load_animation_file(anim_path);
    CHECK(s_loaded != 0u && a_loaded != 0u);
    CHECK(reader.skeleton_joint_count(s_loaded) == 3u);
    CHECK_NEAR(reader.animation_duration(a_loaded), 1.0f, 1e-5f);

    const entt::entity e = reader.create_entity(meta::math::TRS{}, 1u);
    meta::SkinnedMesh sm{};
    sm.skeleton_id = s_loaded;
    sm.layer_count = 1u;
    sm.layers[0] = {a_loaded, 1.0f, 0.0f, 1.0f, 0u, 0u};
    CHECK(reader.attach_skinned_mesh(e, sm));
    CHECK(reader.step(0.016f) == META_OK);
    MetaFrameSnapshot snap{};
    CHECK(reader.swap_and_poll(&snap) == META_OK);
    CHECK(snap.bone_matrix_count == 3u);
    const meta::math::Vec3 v = mul_point(snap.bone_matrices[2], {0.0f, 2.0f, 0.0f});
    CHECK_NEAR(v.x, -2.0f, 2e-2f);
    CHECK_NEAR(v.y,  0.0f, 2e-2f);

    // Invalid inputs must fail gracefully with 0 handle and zero crashes.
    const uint8_t garbage[8] = {0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4};
    CHECK(reader.load_skeleton_memory(nullptr, 0u) == 0u);
    CHECK(reader.load_skeleton_memory(garbage, sizeof(garbage)) == 0u);
    CHECK(reader.load_animation_memory(garbage, sizeof(garbage)) == 0u);
    CHECK(reader.load_skeleton_file((tmp_dir / "nonexistent.ozz").string()) == 0u);
    CHECK(reader.load_animation_file((tmp_dir / "nonexistent.ozz").string()) == 0u);

    // Cyclic skeleton must be rejected.
    meta::animation::SkeletonDesc cyclic;
    cyclic.joints.push_back({"a", 1, meta::math::TRS{}});
    cyclic.joints.push_back({"b", 0, meta::math::TRS{}});
    CHECK(reader.create_skeleton(cyclic) == 0u);

    std::filesystem::remove_all(tmp_dir);
}

// ---------------------------------------------------------------------------
// 6. ozz-animation: Zero Steady-State Heap Allocations
// ---------------------------------------------------------------------------
void test_animation_zero_steady_state_allocations() {
#if META_TEST_TRACK_ALLOCS
    meta::MetaEngine engine(make_config());
    const uint32_t skel_id = engine.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_id = engine.create_animation(make_rotate_z90_clip());
    CHECK(skel_id != 0u && clip_id != 0u);

    for (int i = 0; i < 8; ++i) {
        const entt::entity e = engine.create_entity(meta::math::TRS{{static_cast<float>(i), 0.0f, 0.0f}}, 7u);
        meta::SkinnedMesh sm{};
        sm.skeleton_id = skel_id;
        sm.layer_count = 1u;
        sm.layers[0] = {clip_id, static_cast<float>(i) * 0.1f, 1.0f, 1.0f, 1u, 1u};
        CHECK(engine.attach_skinned_mesh(e, sm));
    }

    // Warm all 3 triple-buffer slots + sampling contexts.
    MetaFrameSnapshot snap{};
    for (int i = 0; i < 6; ++i) {
        CHECK(engine.step(1.0f / 60.0f) == META_OK);
        CHECK(engine.swap_and_poll(&snap) == META_OK);
    }

    g_alloc_count.store(0u, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_release);
    for (int i = 0; i < 60; ++i) {
        CHECK(engine.step(1.0f / 60.0f) == META_OK);
        CHECK(engine.swap_and_poll(&snap) == META_OK);
        CHECK(snap.bone_matrix_count == 24u);
    }
    g_track_allocs.store(false, std::memory_order_release);
    const uint64_t allocs = g_alloc_count.load(std::memory_order_relaxed);
    CHECK(allocs == 0u);
#endif
}

// ---------------------------------------------------------------------------
// 7. RmlUi: Layout Geometry, 0xAABBGGRR Colors, and Draw-Command Coalescing
// ---------------------------------------------------------------------------
void test_rmlui_layout_geometry_colors_and_coalescing() {
    meta::MetaEngine engine(make_config());
    engine.enable_ui(800, 600, 1.0f);

    const std::string rml = R"(
<rml>
<head>
<style>
  body { margin: 0; padding: 0; width: 800px; height: 600px; }
  #red_box   { position: absolute; left: 10px;  top: 20px; width: 100px; height: 50px; background-color: #FF0000; }
  #green_box { position: absolute; left: 150px; top: 20px; width: 80px;  height: 40px; background-color: #00FF00; }
  #blue_box  { position: absolute; left: 260px; top: 20px; width: 60px;  height: 30px; background-color: #0000FF; }
</style>
</head>
<body>
  <div id="red_box"></div>
  <div id="green_box"></div>
  <div id="blue_box"></div>
</body>
</rml>
)";
    CHECK(engine.load_ui_document_rml(rml, "panels.rml", true));

    CHECK(engine.step(0.016f) == META_OK);
    MetaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == META_OK);

    CHECK(snap.ui_vertex_count == 12u); // 3 solid quads x 4 verts
    CHECK(snap.ui_index_count == 18u);  // 3 solid quads x 6 indices
    // All 3 quads share untextured (0) + unclipped (-1, -1) state -> coalesced into 1 draw call!
    CHECK(snap.ui_command_count == 1u);
    CHECK(snap.ui_commands[0].index_offset == 0u);
    CHECK(snap.ui_commands[0].index_count == 18u);
    CHECK(snap.ui_commands[0].texture_id == 0u);
    CHECK(snap.ui_commands[0].scissor_w == -1);
    CHECK(snap.ui_commands[0].scissor_h == -1);

    // Every index is strictly in bounds.
    for (uint32_t i = 0; i < snap.ui_index_count; ++i) {
        CHECK(snap.ui_indices[i] < snap.ui_vertex_count);
    }

    // Verify 0xAABBGGRR color packing and exact pixel bounds for each colored box.
    bool saw_red = false;
    bool saw_green = false;
    bool saw_blue = false;
    float min_rx = 1e9f, max_rx = -1e9f, min_ry = 1e9f, max_ry = -1e9f;
    for (uint32_t i = 0; i < snap.ui_vertex_count; ++i) {
        const MetaUIVertex& v = snap.ui_vertices[i];
        if (v.rgba == 0xFF0000FFu) {
            saw_red = true;
            min_rx = std::min(min_rx, v.x);
            max_rx = std::max(max_rx, v.x);
            min_ry = std::min(min_ry, v.y);
            max_ry = std::max(max_ry, v.y);
        } else if (v.rgba == 0xFF00FF00u) {
            saw_green = true;
        } else if (v.rgba == 0xFFFF0000u) {
            saw_blue = true;
        }
    }
    CHECK(saw_red && saw_green && saw_blue);
    CHECK_NEAR(min_rx, 10.0f, 0.5f);
    CHECK_NEAR(max_rx, 110.0f, 0.5f);
    CHECK_NEAR(min_ry, 20.0f, 0.5f);
    CHECK_NEAR(max_ry, 70.0f, 0.5f);
}

// ---------------------------------------------------------------------------
// 8. RmlUi: Text Layout, Embedded Bitmap Glyph Atlas & Dynamic DOM Mutation
// ---------------------------------------------------------------------------
void test_rmlui_text_and_glyph_atlas() {
    meta::MetaEngine engine(make_config());
    engine.enable_ui(640, 480, 1.0f);

    const std::string rml = R"(
<rml>
<head>
<style>
  body { margin: 0; font-size: 16px; color: #FFFFFF; }
</style>
</head>
<body>
  <div id="lbl">Hi</div>
</body>
</rml>
)";
    CHECK(engine.load_ui_document_rml(rml, "text.rml", true));
    CHECK(engine.step(0.016f) == META_OK);

    MetaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == META_OK);
    // "Hi" has 2 visible characters -> 8 vertices, 12 indices, 1 textured draw command.
    CHECK(snap.ui_vertex_count == 8u);
    CHECK(snap.ui_index_count == 12u);
    CHECK(snap.ui_command_count == 1u);
    const uint32_t atlas_id = snap.ui_commands[0].texture_id;
    CHECK(atlas_id != 0u);

    meta::ui::UiTextureData tex{};
    CHECK(engine.get_ui_generated_texture(atlas_id, tex));
    CHECK(tex.width == 128u && tex.height == 64u);
    CHECK(tex.rgba_premultiplied.size() == 128u * 64u * 4u);
    uint32_t lit_pixels = 0u;
    for (size_t i = 3; i < tex.rgba_premultiplied.size(); i += 4) {
        if (tex.rgba_premultiplied[i] > 0u) {
            ++lit_pixels;
        }
    }
    CHECK(lit_pixels > 500u);

    // Mutate DOM text -> vertex count grows proportionally ("Hello World" = 10 non-space glyphs = 40 verts).
    CHECK(engine.set_ui_element_text("lbl", "Hello World"));
    CHECK(engine.get_ui_element_text("lbl") == "Hello World");
    CHECK(engine.step(0.016f) == META_OK);
    CHECK(engine.swap_and_poll(&snap) == META_OK);
    CHECK(snap.ui_vertex_count == 40u);
    CHECK(snap.ui_index_count == 60u);
}

// ---------------------------------------------------------------------------
// 9. RmlUi: Scissor Clipping & CSS Transform Matrix Support
// ---------------------------------------------------------------------------
void test_rmlui_scissor_and_css_transform() {
    meta::MetaEngine engine(make_config());
    engine.enable_ui(800, 600, 1.0f);

    const std::string rml = R"(
<rml>
<head>
<style>
  body { margin: 0; width: 800px; height: 600px; }
  #clip_box {
    display: block; position: absolute; left: 40px; top: 50px; width: 120px; height: 80px;
    overflow: hidden;
  }
  #inner {
    display: block; width: 300px; height: 200px; background-color: #00FFFF;
  }
  #shifted {
    display: block; position: absolute; left: 10px; top: 10px; width: 20px; height: 20px;
    background-color: #FF00FF;
    transform: translate(100px, 50px);
  }
</style>
</head>
<body>
  <div id="clip_box"><div id="inner"></div></div>
  <div id="shifted"></div>
</body>
</rml>
)";
    CHECK(engine.load_ui_document_rml(rml, "clip_transform.rml", true));
    CHECK(engine.step(0.016f) == META_OK);

    MetaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == META_OK);
    CHECK(snap.ui_command_count >= 2u);

    bool found_scissor = false;
    bool found_unclipped = false;
    for (uint32_t i = 0; i < snap.ui_command_count; ++i) {
        const MetaUIDrawCommand& c = snap.ui_commands[i];
        if (c.scissor_w >= 0 && c.scissor_h >= 0) {
            CHECK(c.scissor_x == 40);
            CHECK(c.scissor_y == 50);
            CHECK(c.scissor_w == 120);
            CHECK(c.scissor_h == 80);
            found_scissor = true;
        } else {
            CHECK(c.scissor_w == -1 && c.scissor_h == -1);
            found_unclipped = true;
        }
    }
    CHECK(found_scissor && found_unclipped);

    // Check CSS translate(100px, 50px) moved #shifted from (10..30, 10..30) to (110..130, 60..80).
    float min_sx = 1e9f, max_sx = -1e9f, min_sy = 1e9f, max_sy = -1e9f;
    bool saw_magenta = false;
    for (uint32_t i = 0; i < snap.ui_vertex_count; ++i) {
        const MetaUIVertex& v = snap.ui_vertices[i];
        if (v.rgba == 0xFFFF00FFu) {
            saw_magenta = true;
            min_sx = std::min(min_sx, v.x);
            max_sx = std::max(max_sx, v.x);
            min_sy = std::min(min_sy, v.y);
            max_sy = std::max(max_sy, v.y);
        }
    }
    CHECK(saw_magenta);
    CHECK_NEAR(min_sx, 110.0f, 0.5f);
    CHECK_NEAR(max_sx, 130.0f, 0.5f);
    CHECK_NEAR(min_sy,  60.0f, 0.5f);
    CHECK_NEAR(max_sy,  80.0f, 0.5f);
}

// ---------------------------------------------------------------------------
// 10. RmlUi: Canonical Mouse Hover/Click, Keyboard, META_INPUT_TEXT & Scroll
// ---------------------------------------------------------------------------
void test_rmlui_canonical_input_events() {
    meta::MetaEngine engine(make_config());
    engine.enable_ui(800, 600, 1.0f);

    const std::string rml = R"(
<rml>
<head>
<style>
  body { margin: 0; width: 800px; height: 600px; font-size: 16px; }
  #btn {
    display: block; position: absolute; left: 50px; top: 50px; width: 120px; height: 40px;
    background-color: #336699;
  }
  #txt {
    display: block; position: absolute; left: 50px; top: 120px; width: 200px; height: 30px;
    background-color: #222222; color: #FFFFFF;
  }
  #scroller {
    display: block; position: absolute; left: 50px; top: 200px; width: 200px; height: 80px;
    overflow: auto; background-color: #111111;
  }
  #tall_child {
    display: block; width: 180px; height: 400px; background-color: #444444;
  }
</style>
</head>
<body>
  <button id="btn">Play</button>
  <input id="txt" type="text" value="" />
  <div id="scroller"><div id="tall_child"></div></div>
</body>
</rml>
)";
    CHECK(engine.load_ui_document_rml(rml, "input.rml", true));

    std::vector<std::string> clicked_ids;
    engine.set_ui_event_callback([&](const std::string& ev_type, const std::string& el_id) {
        if (ev_type == "click") {
            clicked_ids.push_back(el_id);
        }
    });
    CHECK(engine.bind_ui_event("btn", "click"));

    // Initial layout pass so elements have bounding boxes before hit-testing.
    CHECK(engine.step(0.016f) == META_OK);

    // 1) Click button at (100, 70) -> fires "click" on "btn".
    const MetaInputEvent click_btn[] = {
        make_mouse_move(100.0f, 70.0f),
        make_mouse_button(META_MOUSE_PRIMARY, META_INPUT_ACTION_PRESS),
        make_mouse_button(META_MOUSE_PRIMARY, META_INPUT_ACTION_RELEASE),
    };
    CHECK(engine.push_input(click_btn, 3u) == META_OK);
    CHECK(engine.step(0.016f) == META_OK);
    CHECK(clicked_ids.size() == 1u && clicked_ids[0] == "btn");
    CHECK(engine.ui_stats().mouse_interacting);

    // Clicking outside the button does NOT fire another click on "btn".
    const MetaInputEvent click_miss[] = {
        make_mouse_move(700.0f, 500.0f),
        make_mouse_button(META_MOUSE_PRIMARY, META_INPUT_ACTION_PRESS),
        make_mouse_button(META_MOUSE_PRIMARY, META_INPUT_ACTION_RELEASE),
    };
    CHECK(engine.push_input(click_miss, 3u) == META_OK);
    CHECK(engine.step(0.016f) == META_OK);
    CHECK(clicked_ids.size() == 1u);

    // 2) Focus <input id="txt"> at (100, 135), type "Hi!" via META_INPUT_TEXT,
    //    press BACKSPACE via META_INPUT_KEYBOARD, then type '?'.
    const MetaInputEvent focus_and_type[] = {
        make_mouse_move(100.0f, 135.0f),
        make_mouse_button(META_MOUSE_PRIMARY, META_INPUT_ACTION_PRESS),
        make_mouse_button(META_MOUSE_PRIMARY, META_INPUT_ACTION_RELEASE),
        make_text('H'),
        make_text('i'),
        make_text('!'),
        make_key(META_KEY_BACKSPACE, META_INPUT_ACTION_PRESS),
        make_key(META_KEY_BACKSPACE, META_INPUT_ACTION_RELEASE),
        make_text('?'),
    };
    CHECK(engine.push_input(focus_and_type, 9u) == META_OK);
    CHECK(engine.step(0.016f) == META_OK);
    CHECK(engine.get_ui_input_value("txt") == "Hi?");

    // 3) Hover #scroller at (100, 240) and send mouse wheel scroll down (analog_y > 0).
    float sl0 = 0.0f, st0 = 0.0f;
    CHECK(engine.get_ui_element_scroll("scroller", sl0, st0));
    CHECK_NEAR(st0, 0.0f, 1e-3f);

    const MetaInputEvent scroll_events[] = {
        make_mouse_move(100.0f, 240.0f),
        make_mouse_scroll(0.0f, 3.0f),
    };
    CHECK(engine.push_input(scroll_events, 2u) == META_OK);
    CHECK(engine.step(0.016f) == META_OK);

    float sl1 = 0.0f, st1 = 0.0f;
    CHECK(engine.get_ui_element_scroll("scroller", sl1, st1));
    CHECK(st1 > 0.0f);
}

// ---------------------------------------------------------------------------
// 11. RmlUi: External Image Texture Emits Durable META_CMD_REGISTER_ASSET
// ---------------------------------------------------------------------------
void test_rmlui_external_texture_register_asset() {
    meta::MetaEngine engine(make_config());
    engine.enable_ui(640, 480, 1.0f);
    engine.register_ui_texture_metadata("icons/hud.png", 777u, 64, 64);

    const std::string rml = R"(
<rml>
<head>
<style>
  body { margin: 0; }
  img { display: block; width: 64px; height: 64px; }
</style>
</head>
<body>
  <img src="icons/hud.png" />
</body>
</rml>
)";
    CHECK(engine.load_ui_document_rml(rml, "img.rml", true));
    CHECK(engine.step(0.016f) == META_OK);

    MetaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == META_OK);

    bool found_register_cmd = false;
    for (uint32_t i = 0; i < snap.command_count; ++i) {
        const MetaCommand& c = snap.commands[i];
        if (c.type == META_CMD_REGISTER_ASSET && c.handle_id == 777u) {
            CHECK(snap.string_arena != nullptr);
            CHECK(c.payload < snap.string_arena_size);
            CHECK(std::string(snap.string_arena + c.payload) == "icons/hud.png");
            found_register_cmd = true;
        }
    }
    CHECK(found_register_cmd);

    bool found_draw_cmd = false;
    for (uint32_t i = 0; i < snap.ui_command_count; ++i) {
        if (snap.ui_commands[i].texture_id == 777u) {
            found_draw_cmd = true;
        }
    }
    CHECK(found_draw_cmd);
}

// ---------------------------------------------------------------------------
// 12. Transactional Scene Loader: Phase 4 Directives & Rollback
// ---------------------------------------------------------------------------
void test_phase4_scene_loader_and_rollback() {
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "meta_engine_phase4_scene_test";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    // Author valid .ozz files + .rml file.
    {
        meta::MetaEngine exporter(make_config());
        const uint32_t s = exporter.create_skeleton(make_chain_skeleton_desc());
        const uint32_t a = exporter.create_animation(make_rotate_z90_clip());
        CHECK(exporter.save_skeleton_file(s, (tmp_dir / "hero.ozz").string()));
        CHECK(exporter.save_animation_file(a, (tmp_dir / "spin.ozz").string()));
    }
    {
        std::ofstream f(tmp_dir / "hud.rml");
        f << "<rml><head><style>body{display:block;margin:0;} #p{display:block;width:100px;height:40px;background-color:#FFAA00;}</style></head>"
          << "<body><div id=\"p\">HUD</div></body></rml>\n";
    }
    {
        std::ofstream f(tmp_dir / "meta_scene.txt");
        f << "asset 1 meshes/hero.glb\n"
          << "skeleton hero_rig hero.ozz\n"
          << "animation hero_spin spin.ozz\n"
          << "ui_viewport 1024 768 1.0\n"
          << "ui_document hud.rml\n"
          << "entity hero pos 0 0 0 asset 1 skeleton hero_rig anim hero_spin anim_speed 1.0 anim_loop 1\n";
    }

    // Valid scene loads atomically via meta_engine_create(project_root).
    {
        const std::string root = tmp_dir.string();
        meta::MetaEngine engine(make_config(root.c_str()));
        CHECK(engine.step(0.25f) == META_OK);
        MetaFrameSnapshot snap{};
        CHECK(engine.swap_and_poll(&snap) == META_OK);
        CHECK(snap.transform_count == 1u);
        CHECK((snap.transforms[0].flags & META_RENDER_SKINNED) != 0u);
        CHECK(snap.bone_matrix_count == 3u);
        CHECK(snap.ui_vertex_count > 0u);
        CHECK(snap.ui_command_count > 0u);
    }

    // Bad scene (missing UI document) must roll back completely with zero entities or bones.
    {
        std::ofstream f(tmp_dir / "meta_scene.txt");
        f << "asset 1 meshes/hero.glb\n"
          << "skeleton hero_rig hero.ozz\n"
          << "animation hero_spin spin.ozz\n"
          << "ui_document missing_hud.rml\n"
          << "entity hero pos 0 0 0 asset 1 skeleton hero_rig anim hero_spin\n";
    }
    {
        const std::string root = tmp_dir.string();
        meta::MetaEngine engine(make_config(root.c_str()));
        CHECK(engine.step(0.016f) == META_OK);
        MetaFrameSnapshot snap{};
        CHECK(engine.swap_and_poll(&snap) == META_OK);
        CHECK(snap.transform_count == 0u);
        CHECK(snap.bone_matrix_count == 0u);
        CHECK(snap.ui_vertex_count == 0u);
        CHECK(snap.ui_command_count == 0u);
    }

    std::filesystem::remove_all(tmp_dir);
}

// ---------------------------------------------------------------------------
// 13. Multi-Engine + SimulationWorker Concurrency (TSan-clean Verification)
// ---------------------------------------------------------------------------
void test_phase4_concurrent_multi_engine_and_sim_worker() {
    const std::string rml = R"(
<rml>
<head>
<style>
  body { margin: 0; width: 640px; height: 480px; font-size: 14px; }
  #panel { position: absolute; left: 20px; top: 20px; width: 140px; height: 40px; background-color: #228844; }
</style>
</head>
<body><div id="panel">Live HUD</div></body>
</rml>
)";

    // Engine A: SimulationWorker stepping at 120 Hz while host thread pushes inputs & polls.
    meta::MetaEngine eng_a(make_config());
    const uint32_t skel_a = eng_a.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_a = eng_a.create_animation(make_rotate_z90_clip());
    const entt::entity ea = eng_a.create_entity(meta::math::TRS{}, 100u);
    meta::SkinnedMesh sma{};
    sma.skeleton_id = skel_a;
    sma.layer_count = 1u;
    sma.layers[0] = {clip_a, 0.0f, 1.0f, 1.0f, 1u, 1u};
    CHECK(eng_a.attach_skinned_mesh(ea, sma));
    eng_a.enable_ui(640, 480, 1.0f);
    CHECK(eng_a.load_ui_document_rml(rml, "a.rml", true));

    // Engine B: driven on a dedicated thread concurrently with Engine A.
    meta::MetaEngine eng_b(make_config());
    const uint32_t skel_b = eng_b.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_b = eng_b.create_animation(make_translate_clip("tb", {1.0f, 0.0f, 0.0f}));
    const entt::entity eb = eng_b.create_entity(meta::math::TRS{}, 200u);
    meta::SkinnedMesh smb{};
    smb.skeleton_id = skel_b;
    smb.layer_count = 1u;
    smb.layers[0] = {clip_b, 0.0f, 1.0f, 1.0f, 1u, 1u};
    CHECK(eng_b.attach_skinned_mesh(eb, smb));
    eng_b.enable_ui(640, 480, 1.0f);
    CHECK(eng_b.load_ui_document_rml(rml, "b.rml", true));

    CHECK(eng_a.start_sim_worker(120.0));

    std::atomic<bool> b_ok{true};
    std::thread thread_b([&]() {
        MetaFrameSnapshot snap_b{};
        for (int i = 0; i < 40; ++i) {
            const MetaInputEvent ev = make_mouse_move(static_cast<float>(20 + i), 30.0f);
            (void)eng_b.push_input(&ev, 1u);
            if (eng_b.step(1.0f / 60.0f) != META_OK || eng_b.swap_and_poll(&snap_b) != META_OK) {
                b_ok.store(false, std::memory_order_relaxed);
                return;
            }
            if (snap_b.bone_matrix_count != 3u || snap_b.ui_vertex_count == 0u ||
                snap_b.ui_command_count == 0u) {
                b_ok.store(false, std::memory_order_relaxed);
                return;
            }
        }
    });

    uint64_t last_frame = 0u;
    uint32_t observed_valid = 0u;
    for (int i = 0; i < 80; ++i) {
        const MetaInputEvent ev = make_mouse_move(static_cast<float>(30 + i), 35.0f);
        (void)eng_a.push_input(&ev, 1u);
        MetaFrameSnapshot snap_a{};
        CHECK(eng_a.swap_and_poll(&snap_a) == META_OK);
        CHECK(snap_a.frame_index >= last_frame);
        last_frame = snap_a.frame_index;
        if (snap_a.frame_index > 0u) {
            CHECK(snap_a.bone_matrix_count == 3u);
            CHECK(snap_a.ui_vertex_count > 0u);
            CHECK(snap_a.ui_command_count > 0u);
            for (uint32_t idx = 0; idx < snap_a.ui_index_count; ++idx) {
                CHECK(snap_a.ui_indices[idx] < snap_a.ui_vertex_count);
            }
            ++observed_valid;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    thread_b.join();
    eng_a.stop_sim_worker();

    CHECK(b_ok.load(std::memory_order_relaxed));
    CHECK(observed_valid > 0u);
}

struct TestCase {
    const char* name;
    void (*fn)();
};

} // namespace

int main() {
    const TestCase tests[] = {
        {"skeleton_rest_pose_and_skinning_identity", test_skeleton_rest_pose_and_skinning_identity},
        {"animation_sampling_and_skinning_math", test_animation_sampling_and_skinning_math},
        {"animation_multi_layer_blending", test_animation_multi_layer_blending},
        {"multiple_skinned_entities_and_batch_separation", test_multiple_skinned_entities_and_batch_separation},
        {"ozz_binary_archive_roundtrip_and_invalid_inputs", test_ozz_binary_archive_roundtrip_and_invalid_inputs},
        {"animation_zero_steady_state_allocations", test_animation_zero_steady_state_allocations},
        {"rmlui_layout_geometry_colors_and_coalescing", test_rmlui_layout_geometry_colors_and_coalescing},
        {"rmlui_text_and_glyph_atlas", test_rmlui_text_and_glyph_atlas},
        {"rmlui_scissor_and_css_transform", test_rmlui_scissor_and_css_transform},
        {"rmlui_canonical_input_events", test_rmlui_canonical_input_events},
        {"rmlui_external_texture_register_asset", test_rmlui_external_texture_register_asset},
        {"phase4_scene_loader_and_rollback", test_phase4_scene_loader_and_rollback},
        {"phase4_concurrent_multi_engine_and_sim_worker", test_phase4_concurrent_multi_engine_and_sim_worker},
    };

    int passed = 0;
    const int total = static_cast<int>(sizeof(tests) / sizeof(tests[0]));
    for (const TestCase& tc : tests) {
        const int before = g_failures;
        tc.fn();
        if (g_failures == before) {
            ++passed;
            std::printf("[PASS] %s\n", tc.name);
        } else {
            std::printf("[FAIL] %s\n", tc.name);
        }
    }
    std::printf("\nPhase 4 tests: %d/%d passed (%d failures)\n", passed, total, g_failures);
    return g_failures == 0 ? 0 : 1;
}
