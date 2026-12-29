/**
 * @file test_phase4.cpp
 * @brief Comprehensive Phase 4 test suite: ozz-animation skeletal evaluation,
 *        skinning matrix math (RH Y-up), multi-layer blending, .ozz binary
 *        archive round-trip, batch separation, zero steady-state allocations,
 *        RmlUi custom RenderInterface (vertices/indices/commands, 0xAABBGGRR
 *        color packing, draw coalescing, scissor rects, CSS transforms, glyph
 *        atlas), canonical mouse/keyboard/scroll/SKOLLA_INPUT_TEXT input routing,
 *        external texture SKOLLA_CMD_REGISTER_ASSET, transactional scene loading,
 *        and multi-engine + SimulationWorker TSan concurrency.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "animation/animation_system.h"
#include "core/engine.h"
#include "core/scene_loader.h"
#include "core/simulation_worker.h" // SKOLLA_HAS_THREADS
#include "ecs/components.h"
#include "skolla_engine/skolla_engine_c_api.h"
#include "skolla_engine/skolla_input_event.h"
#include "ui/ui_system.h"

// Track steady-state C++ heap allocations on non-sanitizer builds.
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#define SKOLLA_TEST_TRACK_ALLOCS 1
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
#define SKOLLA_TEST_NOINLINE __attribute__((noinline))
#else
#define SKOLLA_TEST_NOINLINE
#endif
SKOLLA_TEST_NOINLINE void operator delete(void* p) noexcept { std::free(p); }
SKOLLA_TEST_NOINLINE void operator delete(void* p, std::size_t) noexcept { std::free(p); }
#else
#define SKOLLA_TEST_TRACK_ALLOCS 0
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

SkollaEngineConfig make_config(const char* project_root = nullptr, uint32_t flags = 0u) {
    SkollaEngineConfig cfg{};
    cfg.abi_version = SKOLLA_ENGINE_ABI_VERSION;
    cfg.struct_size = static_cast<uint32_t>(sizeof(SkollaEngineConfig));
    cfg.project_root_path = project_root;
    cfg.is_compiled_mode = 0u;
    cfg.flags = flags;
    cfg.log_callback = &silent_log;
    return cfg;
}

/** @brief Transforms a 3D point (x, y, z, 1) by a column-major SkollaBoneMatrix. */
skolla::math::Vec3 mul_point(const SkollaBoneMatrix& mat, const skolla::math::Vec3& p) {
    return {
        mat.m[0] * p.x + mat.m[4] * p.y + mat.m[8]  * p.z + mat.m[12],
        mat.m[1] * p.x + mat.m[5] * p.y + mat.m[9]  * p.z + mat.m[13],
        mat.m[2] * p.x + mat.m[6] * p.y + mat.m[10] * p.z + mat.m[14],
    };
}

/** @brief Builds a simple 3-joint vertical chain: root(0,0,0) -> mid(0,1,0) -> tip(0,1,0). */
skolla::animation::SkeletonDesc make_chain_skeleton_desc() {
    skolla::animation::SkeletonDesc desc;
    desc.joints.push_back({"root", -1, skolla::math::TRS{{0.0f, 0.0f, 0.0f}}});
    desc.joints.push_back({"mid",   0, skolla::math::TRS{{0.0f, 1.0f, 0.0f}}});
    desc.joints.push_back({"tip",   1, skolla::math::TRS{{0.0f, 1.0f, 0.0f}}});
    return desc;
}

/** @brief Builds a 1s clip rotating root from 0 to +90 deg CCW around +Z (RH Y-up). */
skolla::animation::AnimationClipDesc make_rotate_z90_clip() {
    constexpr float kHalfPi = 1.57079632679f;
    skolla::animation::AnimationClipDesc clip;
    clip.name = "rotate_z90";
    clip.duration = 1.0f;
    clip.tracks.resize(3);

    clip.tracks[0].translations = {{0.0f, {0.0f, 0.0f, 0.0f}}, {1.0f, {0.0f, 0.0f, 0.0f}}};
    clip.tracks[0].rotations = {
        {0.0f, skolla::math::quat_identity()},
        {1.0f, skolla::math::quat_from_axis_angle({0.0f, 0.0f, 1.0f}, kHalfPi)},
    };
    clip.tracks[0].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}, {1.0f, {1.0f, 1.0f, 1.0f}}};

    clip.tracks[1].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}, {1.0f, {0.0f, 1.0f, 0.0f}}};
    clip.tracks[1].rotations = {{0.0f, skolla::math::quat_identity()}};
    clip.tracks[1].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};

    clip.tracks[2].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}, {1.0f, {0.0f, 1.0f, 0.0f}}};
    clip.tracks[2].rotations = {{0.0f, skolla::math::quat_identity()}};
    clip.tracks[2].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};
    return clip;
}

/** @brief Builds a 1s clip translating root to `target_pos` (constant). */
skolla::animation::AnimationClipDesc make_translate_clip(const char* name, skolla::math::Vec3 pos) {
    skolla::animation::AnimationClipDesc clip;
    clip.name = name;
    clip.duration = 1.0f;
    clip.tracks.resize(3);
    clip.tracks[0].translations = {{0.0f, pos}, {1.0f, pos}};
    clip.tracks[0].rotations = {{0.0f, skolla::math::quat_identity()}};
    clip.tracks[0].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};
    clip.tracks[1].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}};
    clip.tracks[1].rotations = {{0.0f, skolla::math::quat_identity()}};
    clip.tracks[1].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};
    clip.tracks[2].translations = {{0.0f, {0.0f, 1.0f, 0.0f}}};
    clip.tracks[2].rotations = {{0.0f, skolla::math::quat_identity()}};
    clip.tracks[2].scales = {{0.0f, {1.0f, 1.0f, 1.0f}}};
    return clip;
}

SkollaInputEvent make_mouse_move(float x, float y) {
    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_MOUSE;
    ev.action = SKOLLA_INPUT_ACTION_MOVE;
    ev.analog_x = x;
    ev.analog_y = y;
    return ev;
}

SkollaInputEvent make_mouse_button(SkollaMouseButton btn, SkollaInputAction action) {
    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_MOUSE;
    ev.code = static_cast<uint32_t>(btn);
    ev.action = static_cast<uint32_t>(action);
    return ev;
}

SkollaInputEvent make_mouse_scroll(float dx, float dy) {
    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_MOUSE;
    ev.action = SKOLLA_INPUT_ACTION_SCROLL;
    ev.analog_x = dx;
    ev.analog_y = dy;
    return ev;
}

SkollaInputEvent make_key(SkollaKeyCode key, SkollaInputAction action, uint32_t mods = 0u) {
    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_KEYBOARD;
    ev.code = static_cast<uint32_t>(key);
    ev.action = static_cast<uint32_t>(action);
    ev.modifiers = mods;
    return ev;
}

SkollaInputEvent make_text(uint32_t codepoint) {
    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_TEXT;
    ev.code = codepoint;
    ev.action = SKOLLA_INPUT_ACTION_PRESS;
    return ev;
}

// ---------------------------------------------------------------------------
// 1. ozz-animation: Rest Pose & Skinning Identity vs Raw Model Matrices
// ---------------------------------------------------------------------------
void test_skeleton_rest_pose_and_skinning_identity() {
    skolla::SkollaEngine engine(make_config());
    const uint32_t skel_id = engine.create_skeleton(make_chain_skeleton_desc());
    CHECK(skel_id != 0u);
    CHECK(engine.skeleton_joint_count(skel_id) == 3u);

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 10u);
    skolla::SkinnedMesh sm{};
    sm.skeleton_id = skel_id;
    sm.layer_count = 0u; // evaluate rest pose directly
    sm.apply_inverse_bind = 1u;
    CHECK(engine.attach_skinned_mesh(e, sm));

    CHECK(engine.step(0.016f) == SKOLLA_OK);
    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);

    CHECK(snap.transform_count == 1u);
    CHECK(snap.batch_count == 1u);
    CHECK((snap.transforms[0].flags & SKOLLA_RENDER_SKINNED) != 0u);
    CHECK((snap.batches[0].flags & SKOLLA_RENDER_SKINNED) != 0u);
    CHECK(snap.transforms[0].bone_offset == 0u);
    CHECK(snap.transforms[0].bone_count == 3u);
    CHECK(snap.bone_matrix_count == 3u);
    CHECK(snap.bone_matrices != nullptr);

    // At rest pose, skinning matrix (model * inv_bind) must be Identity for every joint.
    for (uint32_t j = 0; j < 3u; ++j) {
        const SkollaBoneMatrix& m = snap.bone_matrices[j];
        for (int c = 0; c < 4; ++c) {
            for (int r = 0; r < 4; ++r) {
                const float expected = (c == r) ? 1.0f : 0.0f;
                CHECK_NEAR(m.m[c * 4 + r], expected, 1e-4f);
            }
        }
    }

    // With apply_inverse_bind = 0, raw model matrices carry joint rest positions (0, 0, 0), (0, 1, 0), (0, 2, 0).
    engine.registry().get<skolla::SkinnedMesh>(e).apply_inverse_bind = 0u;
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.bone_matrix_count == 3u);
    CHECK_NEAR(snap.bone_matrices[0].m[13], 0.0f, 1e-4f);
    CHECK_NEAR(snap.bone_matrices[1].m[13], 1.0f, 1e-4f);
    CHECK_NEAR(snap.bone_matrices[2].m[13], 2.0f, 1e-4f);
}

// ---------------------------------------------------------------------------
// 2. ozz-animation: Sampling, RH Y-Up Rotation Math, Clamping & Looping
// ---------------------------------------------------------------------------
void test_animation_sampling_and_skinning_math() {
    skolla::SkollaEngine engine(make_config());
    const uint32_t skel_id = engine.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_id = engine.create_animation(make_rotate_z90_clip());
    CHECK(skel_id != 0u && clip_id != 0u);
    CHECK_NEAR(engine.animation_duration(clip_id), 1.0f, 1e-5f);

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 11u);
    skolla::SkinnedMesh sm{};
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
        CHECK(engine.step(0.25f) == SKOLLA_OK);
    }
    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.bone_matrix_count == 3u);

    // A bind-pose vertex attached to tip joint at (0, 2, 0) rotated +90 deg CCW
    // around +Z in RH Y-up must land at (-2, 0, 0).
    const skolla::math::Vec3 skinned_v = mul_point(snap.bone_matrices[2], {0.0f, 2.0f, 0.0f});
    CHECK_NEAR(skinned_v.x, -2.0f, 2e-2f);
    CHECK_NEAR(skinned_v.y,  0.0f, 2e-2f);
    CHECK_NEAR(skinned_v.z,  0.0f, 2e-2f);

    // Clamped non-looping clip stays at t=1.0s even after extra steps.
    CHECK(engine.step(0.25f) == SKOLLA_OK);
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    const skolla::math::Vec3 clamped_v = mul_point(snap.bone_matrices[2], {0.0f, 2.0f, 0.0f});
    CHECK_NEAR(clamped_v.x, -2.0f, 2e-2f);

    // Enable looping and play backward by 0.5s -> t = 0.5s (45 deg CCW around +Z).
    auto& comp = engine.registry().get<skolla::SkinnedMesh>(e);
    comp.layers[0].loop = 1u;
    comp.layers[0].speed = -1.0f;
    CHECK(engine.step(0.25f) == SKOLLA_OK);
    CHECK(engine.step(0.25f) == SKOLLA_OK);
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    const skolla::math::Vec3 mid_v = mul_point(snap.bone_matrices[2], {0.0f, 2.0f, 0.0f});
    const float expected_45 = std::sqrt(2.0f);
    CHECK_NEAR(mid_v.x, -expected_45, 2e-2f);
    CHECK_NEAR(mid_v.y,  expected_45, 2e-2f);
    CHECK_NEAR(mid_v.z,  0.0f, 2e-2f);
}

// ---------------------------------------------------------------------------
// 3. ozz-animation: Multi-Layer Blending (BlendingJob)
// ---------------------------------------------------------------------------
void test_animation_multi_layer_blending() {
    skolla::SkollaEngine engine(make_config());
    const uint32_t skel_id = engine.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_x = engine.create_animation(make_translate_clip("move_x", {2.0f, 0.0f, 0.0f}));
    const uint32_t clip_z = engine.create_animation(make_translate_clip("move_z", {0.0f, 0.0f, 2.0f}));
    CHECK(skel_id != 0u && clip_x != 0u && clip_z != 0u);

    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 12u);
    skolla::SkinnedMesh sm{};
    sm.skeleton_id = skel_id;
    sm.layer_count = 2u;
    sm.layers[0] = {clip_x, 0.5f, 0.0f, 0.5f, 1u, 0u};
    sm.layers[1] = {clip_z, 0.5f, 0.0f, 0.5f, 1u, 0u};
    sm.apply_inverse_bind = 0u;
    CHECK(engine.attach_skinned_mesh(e, sm));

    CHECK(engine.step(0.016f) == SKOLLA_OK);
    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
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
    skolla::SkollaEngine engine(make_config());
    const uint32_t skel3 = engine.create_skeleton(make_chain_skeleton_desc());

    skolla::animation::SkeletonDesc desc2;
    desc2.joints.push_back({"base", -1, skolla::math::TRS{}});
    desc2.joints.push_back({"head",  0, skolla::math::TRS{{0.0f, 0.5f, 0.0f}}});
    const uint32_t skel2 = engine.create_skeleton(desc2);
    CHECK(skel3 != 0u && skel2 != 0u);

    // Same asset_id = 50: one rigid, two skinned (one hidden), one skinned with 2-joint rig.
    const entt::entity rigid = engine.create_entity(skolla::math::TRS{}, 50u);
    const entt::entity skinned_a = engine.create_entity(skolla::math::TRS{{1.0f, 0.0f, 0.0f}}, 50u);
    const entt::entity skinned_b = engine.create_entity(skolla::math::TRS{{2.0f, 0.0f, 0.0f}}, 50u);
    const entt::entity skinned_hidden = engine.create_entity(
        skolla::math::TRS{{3.0f, 0.0f, 0.0f}}, 50u, skolla::render_flags::kCastShadows); // not visible

    skolla::SkinnedMesh sm3{};
    sm3.skeleton_id = skel3;
    sm3.layer_count = 0u;
    skolla::SkinnedMesh sm2{};
    sm2.skeleton_id = skel2;
    sm2.layer_count = 0u;
    CHECK(engine.attach_skinned_mesh(skinned_a, sm3));
    CHECK(engine.attach_skinned_mesh(skinned_b, sm2));
    CHECK(engine.attach_skinned_mesh(skinned_hidden, sm3));
    (void)rigid;

    CHECK(engine.step(0.016f) == SKOLLA_OK);
    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);

    // 3 visible transforms: 1 unskinned batch + 1 skinned batch (2 skinned instances).
    CHECK(snap.transform_count == 3u);
    CHECK(snap.batch_count == 2u);
    CHECK(snap.bone_matrix_count == 5u); // 3 + 2 (hidden emitted 0)

    uint32_t rigid_batches = 0u;
    uint32_t skinned_batches = 0u;
    for (uint32_t b = 0; b < snap.batch_count; ++b) {
        const SkollaRenderBatch& batch = snap.batches[b];
        CHECK(batch.asset_id == 50u);
        if ((batch.flags & SKOLLA_RENDER_SKINNED) != 0u) {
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
        const SkollaRenderTransform& t = snap.transforms[i];
        if ((t.flags & SKOLLA_RENDER_SKINNED) != 0u) {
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
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.bone_matrix_count == 2u);
}

// ---------------------------------------------------------------------------
// 5. ozz-animation: .ozz Binary Archive Round-Trip & Invalid Input Guards
// ---------------------------------------------------------------------------
void test_ozz_binary_archive_roundtrip_and_invalid_inputs() {
    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "skolla_engine_phase4_ozz_test";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);
    const std::string skel_path = (tmp_dir / "rig.ozz").string();
    const std::string anim_path = (tmp_dir / "rot.ozz").string();

    {
        skolla::SkollaEngine writer(make_config());
        const uint32_t s = writer.create_skeleton(make_chain_skeleton_desc());
        const uint32_t a = writer.create_animation(make_rotate_z90_clip());
        CHECK(s != 0u && a != 0u);
        CHECK(writer.save_skeleton_file(s, skel_path));
        CHECK(writer.save_animation_file(a, anim_path));
    }

    skolla::SkollaEngine reader(make_config());
    const uint32_t s_loaded = reader.load_skeleton_file(skel_path);
    const uint32_t a_loaded = reader.load_animation_file(anim_path);
    CHECK(s_loaded != 0u && a_loaded != 0u);
    CHECK(reader.skeleton_joint_count(s_loaded) == 3u);
    CHECK_NEAR(reader.animation_duration(a_loaded), 1.0f, 1e-5f);

    const entt::entity e = reader.create_entity(skolla::math::TRS{}, 1u);
    skolla::SkinnedMesh sm{};
    sm.skeleton_id = s_loaded;
    sm.layer_count = 1u;
    sm.layers[0] = {a_loaded, 1.0f, 0.0f, 1.0f, 0u, 0u};
    CHECK(reader.attach_skinned_mesh(e, sm));
    CHECK(reader.step(0.016f) == SKOLLA_OK);
    SkollaFrameSnapshot snap{};
    CHECK(reader.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.bone_matrix_count == 3u);
    const skolla::math::Vec3 v = mul_point(snap.bone_matrices[2], {0.0f, 2.0f, 0.0f});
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
    skolla::animation::SkeletonDesc cyclic;
    cyclic.joints.push_back({"a", 1, skolla::math::TRS{}});
    cyclic.joints.push_back({"b", 0, skolla::math::TRS{}});
    CHECK(reader.create_skeleton(cyclic) == 0u);

    std::filesystem::remove_all(tmp_dir);
}

// ---------------------------------------------------------------------------
// 6. ozz-animation: Zero Steady-State Heap Allocations
// ---------------------------------------------------------------------------
void test_animation_zero_steady_state_allocations() {
#if SKOLLA_TEST_TRACK_ALLOCS
    skolla::SkollaEngine engine(make_config());
    const uint32_t skel_id = engine.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_id = engine.create_animation(make_rotate_z90_clip());
    CHECK(skel_id != 0u && clip_id != 0u);

    for (int i = 0; i < 8; ++i) {
        const entt::entity e = engine.create_entity(skolla::math::TRS{{static_cast<float>(i), 0.0f, 0.0f}}, 7u);
        skolla::SkinnedMesh sm{};
        sm.skeleton_id = skel_id;
        sm.layer_count = 1u;
        sm.layers[0] = {clip_id, static_cast<float>(i) * 0.1f, 1.0f, 1.0f, 1u, 1u};
        CHECK(engine.attach_skinned_mesh(e, sm));
    }

    // Warm all 3 triple-buffer slots + sampling contexts.
    SkollaFrameSnapshot snap{};
    for (int i = 0; i < 6; ++i) {
        CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);
        CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    }

    g_alloc_count.store(0u, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_release);
    for (int i = 0; i < 60; ++i) {
        CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);
        CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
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
    skolla::SkollaEngine engine(make_config());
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

    CHECK(engine.step(0.016f) == SKOLLA_OK);
    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);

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
        const SkollaUIVertex& v = snap.ui_vertices[i];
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
    skolla::SkollaEngine engine(make_config());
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
    CHECK(engine.step(0.016f) == SKOLLA_OK);

    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    // "Hi" has 2 visible characters -> 8 vertices, 12 indices, 1 textured draw command.
    CHECK(snap.ui_vertex_count == 8u);
    CHECK(snap.ui_index_count == 12u);
    CHECK(snap.ui_command_count == 1u);
    const uint32_t atlas_id = snap.ui_commands[0].texture_id;
    CHECK(atlas_id != 0u);

    skolla::ui::UiTextureData tex{};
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
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.ui_vertex_count == 40u);
    CHECK(snap.ui_index_count == 60u);
}

// ---------------------------------------------------------------------------
// 9. RmlUi: Scissor Clipping & CSS Transform Matrix Support
// ---------------------------------------------------------------------------
void test_rmlui_scissor_and_css_transform() {
    skolla::SkollaEngine engine(make_config());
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
    CHECK(engine.step(0.016f) == SKOLLA_OK);

    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.ui_command_count >= 2u);

    bool found_scissor = false;
    bool found_unclipped = false;
    for (uint32_t i = 0; i < snap.ui_command_count; ++i) {
        const SkollaUIDrawCommand& c = snap.ui_commands[i];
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
        const SkollaUIVertex& v = snap.ui_vertices[i];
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
// 10. RmlUi: Canonical Mouse Hover/Click, Keyboard, SKOLLA_INPUT_TEXT & Scroll
// ---------------------------------------------------------------------------
void test_rmlui_canonical_input_events() {
    skolla::SkollaEngine engine(make_config());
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
    CHECK(engine.step(0.016f) == SKOLLA_OK);

    // 1) Click button at (100, 70) -> fires "click" on "btn".
    const SkollaInputEvent click_btn[] = {
        make_mouse_move(100.0f, 70.0f),
        make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_PRESS),
        make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_RELEASE),
    };
    CHECK(engine.push_input(click_btn, 3u) == SKOLLA_OK);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(clicked_ids.size() == 1u && clicked_ids[0] == "btn");
    CHECK(engine.ui_stats().mouse_interacting);

    // Clicking outside the button does NOT fire another click on "btn".
    const SkollaInputEvent click_miss[] = {
        make_mouse_move(700.0f, 500.0f),
        make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_PRESS),
        make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_RELEASE),
    };
    CHECK(engine.push_input(click_miss, 3u) == SKOLLA_OK);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(clicked_ids.size() == 1u);

    // 2) Focus <input id="txt"> at (100, 135), type "Hi!" via SKOLLA_INPUT_TEXT,
    //    press BACKSPACE via SKOLLA_INPUT_KEYBOARD, then type '?'.
    const SkollaInputEvent focus_and_type[] = {
        make_mouse_move(100.0f, 135.0f),
        make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_PRESS),
        make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_RELEASE),
        make_text('H'),
        make_text('i'),
        make_text('!'),
        make_key(SKOLLA_KEY_BACKSPACE, SKOLLA_INPUT_ACTION_PRESS),
        make_key(SKOLLA_KEY_BACKSPACE, SKOLLA_INPUT_ACTION_RELEASE),
        make_text('?'),
    };
    CHECK(engine.push_input(focus_and_type, 9u) == SKOLLA_OK);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.get_ui_input_value("txt") == "Hi?");

    // 3) Hover #scroller at (100, 240) and send mouse wheel scroll down (analog_y > 0).
    float sl0 = 0.0f, st0 = 0.0f;
    CHECK(engine.get_ui_element_scroll("scroller", sl0, st0));
    CHECK_NEAR(st0, 0.0f, 1e-3f);

    const SkollaInputEvent scroll_events[] = {
        make_mouse_move(100.0f, 240.0f),
        make_mouse_scroll(0.0f, 3.0f),
    };
    CHECK(engine.push_input(scroll_events, 2u) == SKOLLA_OK);
    CHECK(engine.step(0.016f) == SKOLLA_OK);

    float sl1 = 0.0f, st1 = 0.0f;
    CHECK(engine.get_ui_element_scroll("scroller", sl1, st1));
    CHECK(st1 > 0.0f);
}

// ---------------------------------------------------------------------------
// 11. RmlUi: External Image Texture Emits Durable SKOLLA_CMD_REGISTER_ASSET
// ---------------------------------------------------------------------------
void test_rmlui_external_texture_register_asset() {
    skolla::SkollaEngine engine(make_config());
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
    CHECK(engine.step(0.016f) == SKOLLA_OK);

    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);

    bool found_register_cmd = false;
    for (uint32_t i = 0; i < snap.command_count; ++i) {
        const SkollaCommand& c = snap.commands[i];
        if (c.type == SKOLLA_CMD_REGISTER_ASSET && c.handle_id == 777u) {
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
        std::filesystem::temp_directory_path() / "skolla_engine_phase4_scene_test";
    std::filesystem::remove_all(tmp_dir);
    std::filesystem::create_directories(tmp_dir);

    // Author valid .ozz files + .rml file.
    {
        skolla::SkollaEngine exporter(make_config());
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
        std::ofstream f(tmp_dir / "skolla_scene.txt");
        f << "asset 1 meshes/hero.glb\n"
          << "skeleton hero_rig hero.ozz\n"
          << "animation hero_spin spin.ozz\n"
          << "ui_viewport 1024 768 1.0\n"
          << "ui_document hud.rml\n"
          << "entity hero pos 0 0 0 asset 1 skeleton hero_rig anim hero_spin anim_speed 1.0 anim_loop 1\n";
    }

    // Valid scene loads atomically via skolla_engine_create(project_root).
    {
        const std::string root = tmp_dir.string();
        skolla::SkollaEngine engine(make_config(root.c_str()));
        CHECK(engine.step(0.25f) == SKOLLA_OK);
        SkollaFrameSnapshot snap{};
        CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
        CHECK(snap.transform_count == 1u);
        CHECK((snap.transforms[0].flags & SKOLLA_RENDER_SKINNED) != 0u);
        CHECK(snap.bone_matrix_count == 3u);
        CHECK(snap.ui_vertex_count > 0u);
        CHECK(snap.ui_command_count > 0u);
    }

    // Bad scene (missing UI document) must roll back completely with zero entities or bones.
    {
        std::ofstream f(tmp_dir / "skolla_scene.txt");
        f << "asset 1 meshes/hero.glb\n"
          << "skeleton hero_rig hero.ozz\n"
          << "animation hero_spin spin.ozz\n"
          << "ui_document missing_hud.rml\n"
          << "entity hero pos 0 0 0 asset 1 skeleton hero_rig anim hero_spin\n";
    }
    {
        const std::string root = tmp_dir.string();
        skolla::SkollaEngine engine(make_config(root.c_str()));
        CHECK(engine.step(0.016f) == SKOLLA_OK);
        SkollaFrameSnapshot snap{};
        CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
        CHECK(snap.transform_count == 0u);
        CHECK(snap.bone_matrix_count == 0u);
        CHECK(snap.ui_vertex_count == 0u);
        CHECK(snap.ui_command_count == 0u);
    }

    std::filesystem::remove_all(tmp_dir);
}

#if SKOLLA_HAS_THREADS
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
    skolla::SkollaEngine eng_a(make_config());
    const uint32_t skel_a = eng_a.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_a = eng_a.create_animation(make_rotate_z90_clip());
    const entt::entity ea = eng_a.create_entity(skolla::math::TRS{}, 100u);
    skolla::SkinnedMesh sma{};
    sma.skeleton_id = skel_a;
    sma.layer_count = 1u;
    sma.layers[0] = {clip_a, 0.0f, 1.0f, 1.0f, 1u, 1u};
    CHECK(eng_a.attach_skinned_mesh(ea, sma));
    eng_a.enable_ui(640, 480, 1.0f);
    CHECK(eng_a.load_ui_document_rml(rml, "a.rml", true));

    // Engine B: driven on a dedicated thread concurrently with Engine A.
    skolla::SkollaEngine eng_b(make_config());
    const uint32_t skel_b = eng_b.create_skeleton(make_chain_skeleton_desc());
    const uint32_t clip_b = eng_b.create_animation(make_translate_clip("tb", {1.0f, 0.0f, 0.0f}));
    const entt::entity eb = eng_b.create_entity(skolla::math::TRS{}, 200u);
    skolla::SkinnedMesh smb{};
    smb.skeleton_id = skel_b;
    smb.layer_count = 1u;
    smb.layers[0] = {clip_b, 0.0f, 1.0f, 1.0f, 1u, 1u};
    CHECK(eng_b.attach_skinned_mesh(eb, smb));
    eng_b.enable_ui(640, 480, 1.0f);
    CHECK(eng_b.load_ui_document_rml(rml, "b.rml", true));

    CHECK(eng_a.start_sim_worker(120.0));

    std::atomic<bool> b_ok{true};
    std::thread thread_b([&]() {
        SkollaFrameSnapshot snap_b{};
        for (int i = 0; i < 40; ++i) {
            const SkollaInputEvent ev = make_mouse_move(static_cast<float>(20 + i), 30.0f);
            (void)eng_b.push_input(&ev, 1u);
            if (eng_b.step(1.0f / 60.0f) != SKOLLA_OK || eng_b.swap_and_poll(&snap_b) != SKOLLA_OK) {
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
        const SkollaInputEvent ev = make_mouse_move(static_cast<float>(30 + i), 35.0f);
        (void)eng_a.push_input(&ev, 1u);
        SkollaFrameSnapshot snap_a{};
        CHECK(eng_a.swap_and_poll(&snap_a) == SKOLLA_OK);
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
#endif // SKOLLA_HAS_THREADS

// ===========================================================================
// Regression tests
// ===========================================================================

/** @brief A scratch directory removed on scope exit. */
struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const char* name)
        : path(std::filesystem::temp_directory_path() / name) {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() { std::filesystem::remove_all(path); }
    [[nodiscard]] std::string file(const char* name) const { return (path / name).string(); }
    void write(const char* name, const std::string& text) const {
        std::ofstream(path / name, std::ios::binary) << text;
    }
};

/** @brief Header-only PNG: enough for the engine to learn the image size. */
std::string png_header(uint8_t size) {
    const unsigned char h[26] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D',
                                 'R', 0, 0, 0, size, 0, 0, 0, size, 8, 6};
    return std::string(reinterpret_cast<const char*>(h), sizeof(h));
}

/** @brief root -> armL(x=-1), armR(x=+1); handL under armL. NOT listed depth-first. */
skolla::animation::SkeletonDesc make_branched_skeleton_desc() {
    skolla::animation::SkeletonDesc desc;
    desc.joints.push_back({"root", -1, skolla::math::TRS{}});
    desc.joints.push_back({"armL", 0, skolla::math::TRS{{-1.0f, 0.0f, 0.0f}}});
    desc.joints.push_back({"armR", 0, skolla::math::TRS{{1.0f, 0.0f, 0.0f}}});
    desc.joints.push_back({"handL", 1, skolla::math::TRS{{-1.0f, 0.0f, 0.0f}}});
    return desc;
}

/** @brief Keeps every joint at rest except armR, raised to y=5. */
skolla::animation::AnimationClipDesc make_raise_arm_r_clip(uint32_t skeleton_id) {
    skolla::animation::AnimationClipDesc clip;
    clip.duration = 1.0f;
    clip.skeleton_id = skeleton_id;
    clip.tracks.resize(4);
    const float x[] = {0.0f, -1.0f, 1.0f, -1.0f};
    for (size_t i = 0; i < 4; ++i) {
        clip.tracks[i].translations = {{0.0f, {x[i], i == 2 ? 5.0f : 0.0f, 0.0f}}};
    }
    return clip;
}

void test_skeleton_keeps_authoring_joint_order() {
    TempDir dir("skolla_engine_phase4_order");
    skolla::SkollaEngine engine(make_config());
    const uint32_t skel = engine.create_skeleton(make_branched_skeleton_desc());
    CHECK(skel != 0u);
    const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u);
    skolla::SkinnedMesh sm{};
    sm.skeleton_id = skel;
    sm.layer_count = 0u;
    sm.apply_inverse_bind = 0u;
    CHECK(engine.attach_skinned_mesh(e, sm));

    SkollaFrameSnapshot snap{};
    const auto evaluate = [&] {
        engine.step(0.016f);
        engine.swap_and_poll(&snap);
    };
    const float rest_x[] = {0.0f, -1.0f, 1.0f, -2.0f};
    evaluate();
    CHECK(snap.bone_matrix_count == 4u);
    for (int i = 0; i < 4; ++i) {
        CHECK_NEAR(snap.bone_matrices[i].m[12], rest_x[i], 1e-3f);
    }

    // Tracks authored in desc order reach the right joints.
    auto& comp = engine.registry().get<skolla::SkinnedMesh>(e);
    comp.layer_count = 1u;
    comp.layers[0].clip_id = engine.create_animation(make_raise_arm_r_clip(skel));
    CHECK(comp.layers[0].clip_id != 0u);
    evaluate();
    for (int i = 0; i < 4; ++i) {
        CHECK_NEAR(snap.bone_matrices[i].m[12], rest_x[i], 2e-3f);
        CHECK_NEAR(snap.bone_matrices[i].m[13], i == 2 ? 5.0f : 0.0f, 5e-3f);
    }

    // Without the skeleton id the order is unknown: rejected, never misapplied.
    comp.layers[0].clip_id = engine.create_animation(make_raise_arm_r_clip(0u));
    evaluate();
    CHECK_NEAR(snap.bone_matrices[2].m[13], 0.0f, 1e-3f);

    // Inverse binds are given in the same order as the emitted bones.
    SkollaBoneMatrix inverse_binds[4]{};
    for (auto& m : inverse_binds) {
        m.m[0] = m.m[5] = m.m[10] = m.m[15] = 1.0f;
    }
    inverse_binds[2].m[12] = 10.0f;
    CHECK(engine.set_skeleton_inverse_bind_matrices(skel, inverse_binds, 4u));
    comp.apply_inverse_bind = 1u;
    comp.layer_count = 0u;
    evaluate();
    CHECK_NEAR(snap.bone_matrices[2].m[12], 11.0f, 1e-3f);
    CHECK_NEAR(snap.bone_matrices[3].m[12], -2.0f, 1e-3f);

    // The order survives an .ozz round trip.
    CHECK(engine.save_skeleton_file(skel, dir.file("s.ozz")));
    const uint32_t loaded = engine.load_skeleton_file(dir.file("s.ozz"));
    CHECK(loaded != 0u);
    comp.skeleton_id = loaded;
    comp.apply_inverse_bind = 0u;
    evaluate();
    for (int i = 0; i < 4; ++i) {
        CHECK_NEAR(snap.bone_matrices[i].m[12], rest_x[i], 1e-3f);
    }

    // A mesh's own bone list selects and orders the output.
    CHECK(!engine.set_skeleton_bone_order(loaded, {"handL", "nope"}));
    CHECK(engine.set_skeleton_bone_order(loaded, {"handL", "root"}));
    CHECK(engine.skeleton_bone_count(loaded) == 2u);
    evaluate();
    CHECK(snap.bone_matrix_count == 2u && snap.transforms[0].bone_count == 2u);
    CHECK_NEAR(snap.bone_matrices[0].m[12], -2.0f, 1e-3f);
    CHECK_NEAR(snap.bone_matrices[1].m[12], 0.0f, 1e-3f);
}

void test_truncated_archives_are_rejected() {
    skolla::animation::AnimationSystem system;
    const uint32_t chain = system.create_skeleton(make_chain_skeleton_desc());
    const uint32_t branched = system.create_skeleton(make_branched_skeleton_desc());
    const uint32_t clip = system.create_animation(make_rotate_z90_clip());
    std::vector<uint8_t> plain;
    std::vector<uint8_t> ordered;
    std::vector<uint8_t> animation;
    CHECK(system.serialize_skeleton(chain, plain));
    CHECK(system.serialize_skeleton(branched, ordered));
    CHECK(system.serialize_animation(clip, animation));

    for (size_t n = 1; n < plain.size(); ++n) {
        CHECK(system.load_skeleton_memory(plain.data(), n) == 0u);
    }
    // Cutting exactly the appended 16-byte order block leaves a valid plain file.
    for (size_t n = 1; n < ordered.size(); ++n) {
        CHECK(n == ordered.size() - 16u || system.load_skeleton_memory(ordered.data(), n) == 0u);
    }
    for (size_t n = 1; n < animation.size(); ++n) {
        CHECK(system.load_animation_memory(animation.data(), n) == 0u);
    }
    CHECK(system.load_skeleton_memory(plain.data(), plain.size()) != 0u);
    CHECK(system.load_animation_memory(animation.data(), animation.size()) != 0u);
}

void test_reloaded_clip_does_not_reuse_sampling_cache() {
    skolla::animation::AnimationSystem system;
    skolla::animation::SkeletonDesc desc;
    desc.joints.push_back({"root", -1, skolla::math::TRS{}});
    const uint32_t skel = system.create_skeleton(desc);
    const auto bytes_of = [&](float y) {
        skolla::animation::AnimationClipDesc clip;
        clip.tracks.resize(1);
        for (int i = 0; i < 64; ++i) {
            clip.tracks[0].translations.push_back({static_cast<float>(i) / 64.0f, {0.0f, y, 0.0f}});
        }
        const uint32_t id = system.create_animation(clip);
        std::vector<uint8_t> bytes;
        system.serialize_animation(id, bytes);
        system.unload_animation(id);
        return bytes;
    };
    const auto one = bytes_of(1.0f);
    const auto seven = bytes_of(7.0f);
    skolla::SkinnedMesh sm{};
    sm.skeleton_id = skel;
    sm.apply_inverse_bind = 0u;
    sm.layers[0].time = 0.9f;
    std::vector<SkollaBoneMatrix> bones;
    bones.reserve(8);
    for (int i = 0; i < 4; ++i) {
        const auto& bytes = (i % 2 == 0) ? one : seven;
        sm.layers[0].clip_id = system.load_animation_memory(bytes.data(), bytes.size());
        bones.clear();
        uint32_t offset = 0u;
        uint32_t count = 0u;
        CHECK(system.evaluate_entity(static_cast<entt::entity>(1), sm, bones, offset, count));
        CHECK_NEAR(bones[0].m[13], (i % 2 == 0) ? 1.0f : 7.0f, 1e-2f);
        CHECK(system.unload_animation(sm.layers[0].clip_id));
    }
}

#if SKOLLA_HAS_THREADS
void test_parallel_rig_evaluation_matches_serial() {
    constexpr int kJoints = 64;
    constexpr int kRigs = 48; // 3072 joints: above the parallel threshold
    skolla::animation::SkeletonDesc desc;
    skolla::animation::AnimationClipDesc clip;
    clip.duration = 1.0f;
    clip.tracks.resize(kJoints);
    for (int j = 0; j < kJoints; ++j) {
        desc.joints.push_back({"j" + std::to_string(j), j - 1, skolla::math::TRS{{0.0f, 0.1f, 0.0f}}});
        clip.tracks[static_cast<size_t>(j)].translations = {{0.0f, {0.0f, 0.1f, 0.0f}}};
        clip.tracks[static_cast<size_t>(j)].rotations = {
            {0.0f, skolla::math::quat_identity()},
            {1.0f, skolla::math::quat_from_axis_angle({0.0f, 0.0f, 1.0f}, 0.05f)}};
    }

    const auto run = [&](std::vector<SkollaBoneMatrix>& out, bool* ok) {
        skolla::SkollaEngine engine(make_config());
        const uint32_t skel = engine.create_skeleton(desc);
        const uint32_t anim = engine.create_animation(clip);
        for (int i = 0; i < kRigs; ++i) {
            // Interleaved assets: batching reorders the instances.
            const entt::entity e = engine.create_entity(skolla::math::TRS{}, 1u + (i % 2));
            skolla::SkinnedMesh sm{};
            sm.skeleton_id = skel;
            sm.layers[0].clip_id = anim;
            sm.layers[0].time = static_cast<float>(i) / kRigs;
            sm.layers[0].playing = 0u;
            engine.attach_skinned_mesh(e, sm);
        }
        SkollaFrameSnapshot snap{};
        for (int frame = 0; frame < 20; ++frame) {
            engine.step(0.016f);
            engine.swap_and_poll(&snap);
        }
        *ok = snap.bone_matrix_count == kRigs * kJoints && snap.batch_count == 2u;
        for (uint32_t i = 0; *ok && i < snap.transform_count; ++i) {
            // Contiguous in instance order.
            *ok = snap.transforms[i].bone_offset == i * kJoints;
        }
        out.assign(snap.bone_matrices, snap.bone_matrices + snap.bone_matrix_count);
    };

    // Two engines at once also exercises the busy-pool fallback (TSan).
    std::vector<SkollaBoneMatrix> a;
    std::vector<SkollaBoneMatrix> b;
    bool ok_a = false;
    bool ok_b = false;
    std::thread other([&] { run(b, &ok_b); });
    run(a, &ok_a);
    other.join();
    CHECK(ok_a && ok_b);
    CHECK(a.size() == b.size());
    CHECK(std::memcmp(a.data(), b.data(), a.size() * sizeof(SkollaBoneMatrix)) == 0);

    // Against single-rig (serial) evaluation of the same poses.
    skolla::animation::AnimationSystem system;
    skolla::SkinnedMesh sm{};
    sm.skeleton_id = system.create_skeleton(desc);
    sm.layers[0].clip_id = system.create_animation(clip);
    std::vector<SkollaBoneMatrix> single;
    uint32_t checked = 0u;
    for (int i = 0; i < kRigs; ++i) {
        sm.layers[0].time = static_cast<float>(i) / kRigs;
        single.clear();
        uint32_t offset = 0u;
        uint32_t count = 0u;
        CHECK(system.evaluate_entity(static_cast<entt::entity>(i), sm, single, offset, count));
        for (size_t at = 0; at + single.size() <= a.size(); at += single.size()) {
            if (std::memcmp(&a[at], single.data(), single.size() * sizeof(SkollaBoneMatrix)) == 0) {
                ++checked;
                break;
            }
        }
    }
    CHECK(checked == kRigs);
}
#endif // SKOLLA_HAS_THREADS

// ---------------------------------------------------------------------------
// UI helpers
// ---------------------------------------------------------------------------

struct UiFrame {
    std::vector<SkollaUIVertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<SkollaUIDrawCommand> commands;
    void render(skolla::ui::UiSystem& ui) {
        vertices.clear();
        indices.clear();
        commands.clear();
        ui.update_and_render(0.016f, vertices, indices, commands);
    }
};

SkollaInputEvent make_touch(uint32_t finger, float x, float y, SkollaInputAction action) {
    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_TOUCH;
    ev.device_instance_id = finger;
    ev.analog_x = x;
    ev.analog_y = y;
    ev.action = static_cast<uint32_t>(action);
    return ev;
}

/** @brief Sends one event and returns the ui_flags the UI gave it. */
uint32_t send(skolla::ui::UiSystem& ui, SkollaInputEvent ev) {
    std::vector<SkollaInputEvent> events{ev};
    ui.process_inputs(events);
    return events[0].ui_flags;
}

void test_ui_input_flags_and_ownership() {
    skolla::ui::UiSystem ui(800, 600, 1.0f);
    CHECK(ui.load_document_rml(R"(
<rml><head><style>
  body { display: block; margin: 0; width: 800px; height: 600px; font-size: 16px; }
  div, button, input { display: block; position: absolute; left: 50px; width: 200px; height: 30px; }
  #btn { top: 50px; background-color: #336699; }
  #chat { top: 150px; background-color: #222222; }
  #label { top: 250px; }
  #vignette { top: 300px; background-color: #00000080; }
  #blocker { top: 350px; }
</style></head><body>
  <button id="btn">Go</button>
  <input id="chat" type="text" />
  <div id="label">HP 100</div>
  <div id="vignette" skolla-pointer="pass"></div>
  <div id="blocker" skolla-pointer="block"></div>
</body></rml>)"));
    int clicks = 0;
    ui.set_event_callback([&](const std::string&, const std::string&) { ++clicks; });
    CHECK(ui.bind_event("btn", "click"));
    UiFrame frame;
    frame.render(ui);

    const uint32_t pointer = SKOLLA_INPUT_UI_POINTER;
    const uint32_t text = SKOLLA_INPUT_UI_TEXT;
    const auto move = [&](float x, float y) { return send(ui, make_mouse_move(x, y)); };
    const auto press = [&] {
        return send(ui, make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_PRESS));
    };
    const auto release = [&] {
        return send(ui, make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_RELEASE));
    };

    // A full-screen transparent body and plain text do not block the game.
    CHECK(move(600, 500) == 0u);
    CHECK(press() == 0u);
    CHECK(release() == 0u);
    CHECK(move(60, 260) == 0u);
    CHECK(move(60, 310) == 0u);       // skolla-pointer="pass"
    CHECK(move(60, 360) == pointer);  // skolla-pointer="block"
    CHECK((ui.input_state() & SKOLLA_UI_POINTER_OVER) != 0u);

    // A press on the UI keeps the pointer until released, wherever it goes.
    CHECK(move(100, 65) == pointer);
    CHECK(press() == pointer);
    CHECK(move(600, 500) == pointer);
    CHECK(release() == pointer);
    // A game drag stays the game's while crossing the UI, and clicks nothing.
    CHECK(press() == 0u);
    CHECK(move(100, 65) == 0u);
    CHECK((ui.input_state() & SKOLLA_UI_POINTER_OVER) == 0u);
    CHECK(release() == 0u);
    CHECK(clicks == 0);

    // A key already held when typing starts is released to the game.
    const auto key = [&](SkollaKeyCode code, SkollaInputAction action, uint32_t mods = 0u) {
        return send(ui, make_key(code, action, mods));
    };
    CHECK(key(SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_PRESS) == 0u);
    move(100, 165);
    press();
    release();
    CHECK((ui.input_state() & SKOLLA_UI_TEXT_FOCUS) != 0u);
    CHECK((key(SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_RELEASE) & text) == 0u);

    CHECK((key(SKOLLA_KEY_A, SKOLLA_INPUT_ACTION_PRESS) & text) != 0u);
    CHECK((send(ui, make_text('a')) & text) != 0u);
    CHECK((key(SKOLLA_KEY_A, SKOLLA_INPUT_ACTION_RELEASE) & text) != 0u);
    CHECK((key(SKOLLA_KEY_F1, SKOLLA_INPUT_ACTION_PRESS) & text) == 0u);
    CHECK((key(SKOLLA_KEY_F1, SKOLLA_INPUT_ACTION_RELEASE) & text) == 0u);
    CHECK((key(SKOLLA_KEY_S, SKOLLA_INPUT_ACTION_PRESS, SKOLLA_MOD_CTRL) & text) == 0u);
    key(SKOLLA_KEY_S, SKOLLA_INPUT_ACTION_RELEASE, SKOLLA_MOD_CTRL);
    CHECK((key(SKOLLA_KEY_A, SKOLLA_INPUT_ACTION_PRESS, SKOLLA_MOD_CTRL) & text) != 0u);
    key(SKOLLA_KEY_A, SKOLLA_INPUT_ACTION_RELEASE);

    // Home + Delete edit the field.
    send(ui, make_text('x'));
    send(ui, make_text('y'));
    key(SKOLLA_KEY_HOME, SKOLLA_INPUT_ACTION_PRESS);
    key(SKOLLA_KEY_HOME, SKOLLA_INPUT_ACTION_RELEASE);
    key(SKOLLA_KEY_DELETE, SKOLLA_INPUT_ACTION_PRESS);
    key(SKOLLA_KEY_DELETE, SKOLLA_INPUT_ACTION_RELEASE);
    CHECK(ui.get_input_value("chat") == "y"); // Ctrl+A had selected "a"
    key(SKOLLA_KEY_END, SKOLLA_INPUT_ACTION_PRESS);
    key(SKOLLA_KEY_END, SKOLLA_INPUT_ACTION_RELEASE);
    send(ui, make_text('z'));
    CHECK(ui.get_input_value("chat") == "yz");

    // Escape leaves the text box; its release matches its press.
    CHECK((key(SKOLLA_KEY_ESCAPE, SKOLLA_INPUT_ACTION_PRESS) & text) != 0u);
    CHECK((ui.input_state() & SKOLLA_UI_TEXT_FOCUS) == 0u);
    CHECK((key(SKOLLA_KEY_ESCAPE, SKOLLA_INPUT_ACTION_RELEASE) & text) != 0u);
    CHECK(key(SKOLLA_KEY_Q, SKOLLA_INPUT_ACTION_PRESS) == 0u);
    key(SKOLLA_KEY_Q, SKOLLA_INPUT_ACTION_RELEASE);

    // Clicking the game world also leaves it.
    move(100, 165);
    press();
    release();
    CHECK((ui.input_state() & SKOLLA_UI_TEXT_FOCUS) != 0u);
    move(600, 500);
    press();
    release();
    CHECK((ui.input_state() & SKOLLA_UI_TEXT_FOCUS) == 0u);

    // Raw mouse-look motion never belongs to the UI.
    move(100, 65);
    SkollaInputEvent look = make_mouse_move(3.0f, -2.0f);
    look.code = SKOLLA_MOUSE_MOTION_RELATIVE;
    CHECK(send(ui, look) == 0u);

    // Two fingers: one steering the game, one tapping a button.
    move(600, 500);
    CHECK(send(ui, make_touch(1, 600, 500, SKOLLA_INPUT_ACTION_PRESS)) == 0u);
    CHECK(send(ui, make_touch(2, 100, 65, SKOLLA_INPUT_ACTION_PRESS)) == pointer);
    CHECK(send(ui, make_touch(1, 620, 480, SKOLLA_INPUT_ACTION_MOVE)) == 0u);
    CHECK(send(ui, make_touch(2, 100, 65, SKOLLA_INPUT_ACTION_RELEASE)) == pointer);
    CHECK(send(ui, make_touch(1, 620, 480, SKOLLA_INPUT_ACTION_RELEASE)) == 0u);
    CHECK(clicks == 1);

    // Lost input releases everything without clicking.
    move(100, 65);
    CHECK(press() == pointer);
    ui.release_all_inputs();
    frame.render(ui);
    CHECK(ui.input_state() == SKOLLA_UI_POINTER_OVER); // the cursor is still on the button
    CHECK(release() == 0u);
    CHECK(clicks == 1);
}

void test_engine_input_flags_reach_gameplay_and_overflow() {
    skolla::SkollaEngine engine(make_config());
    engine.enable_ui(800, 600, 1.0f);
    CHECK(engine.load_ui_document_rml(
        "<rml><head><style>body{display:block;margin:0;width:800px;height:600px;font-size:16px;}"
        "input,button{display:block;position:absolute;left:10px;width:100px;height:30px;"
        "background-color:#333;} input{top:10px;} button{top:60px;}</style></head>"
        "<body><input type=\"text\" id=\"chat\"/><button id=\"btn\">x</button></body></rml>"));
    int clicks = 0;
    engine.set_ui_event_callback([&](const std::string&, const std::string&) { ++clicks; });
    CHECK(engine.bind_ui_event("btn", "click"));
    CHECK(engine.step(0.016f) == SKOLLA_OK);

    // The demo gameplay system ignores keys typed into the text box.
    const float amplitude = engine.demo_state().amplitude;
    const SkollaInputEvent typing[] = {
        make_mouse_move(20.0f, 20.0f),
        make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_PRESS),
        make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_RELEASE),
        make_key(SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_PRESS),
    };
    CHECK(engine.push_input(typing, 4u) == SKOLLA_OK);
    CHECK(engine.step(0.1f) == SKOLLA_OK);
    CHECK_NEAR(engine.demo_state().amplitude, amplitude, 1e-6f);
    CHECK((engine.ui_input_state() & SKOLLA_UI_TEXT_FOCUS) != 0u);

    // Queue overflow: the held button is released without clicking.
    const SkollaInputEvent down[] = {
        make_mouse_move(20.0f, 70.0f),
        make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_PRESS),
    };
    CHECK(engine.push_input(down, 2u) == SKOLLA_OK);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    const std::vector<SkollaInputEvent> flood(skolla::InputQueue::kCapacity + 16u,
                                            make_mouse_move(20.0f, 70.0f));
    CHECK(engine.push_input(flood.data(), static_cast<uint32_t>(flood.size())) ==
          SKOLLA_ERR_QUEUE_FULL);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    const SkollaInputEvent up = make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_RELEASE);
    CHECK(engine.push_input(&up, 1u) == SKOLLA_OK);
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(clicks == 0);
}

void test_ui_perspective_and_clip_masks() {
    skolla::ui::UiSystem ui(800, 600, 1.0f);
    CHECK(ui.load_document_rml(R"(
<rml><head><style>
  body { display: block; margin: 0; width: 800px; height: 600px; }
  div { display: block; }
  #tilted { position: absolute; left: 500px; top: 100px; width: 200px; height: 200px;
            background-color: #00ff00; transform: perspective(300px) rotateY(60deg); }
  #round { position: absolute; left: 100px; top: 100px; width: 100px; height: 100px;
           overflow: hidden; border-radius: 40px; }
  #spun { position: absolute; left: 100px; top: 350px; width: 100px; height: 100px;
          overflow: hidden; transform: rotate(45deg); }
  .fill { width: 300px; height: 300px; }
  #red { background-color: #ff0000; }
  #blue { background-color: #0000ff; }
</style></head><body>
  <div id="tilted"></div>
  <div id="round"><div id="red" class="fill"></div></div>
  <div id="spun"><div id="blue" class="fill"></div></div>
</body></rml>)"));
    UiFrame frame;
    frame.render(ui);

    std::vector<SkollaUIVertex> green;
    uint32_t red = 0u;
    uint32_t blue = 0u;
    for (const uint32_t index : frame.indices) {
        CHECK(index < frame.vertices.size());
        const SkollaUIVertex& v = frame.vertices[index];
        if (v.rgba == 0xFF00FF00u) {
            green.push_back(v);
        } else if (v.rgba == 0xFF0000FFu) {
            ++red;
            // Inside the rounded rect (100..200, radius 40).
            const float dx = std::max({140.0f - v.x, v.x - 160.0f, 0.0f});
            const float dy = std::max({140.0f - v.y, v.y - 160.0f, 0.0f});
            CHECK(std::sqrt(dx * dx + dy * dy) <= 40.75f);
            CHECK(v.x >= 99.5f && v.x <= 200.5f && v.y >= 99.5f && v.y <= 200.5f);
        } else if (v.rgba == 0xFFFF0000u) {
            ++blue;
            // Inside the square rotated 45 degrees about (150, 400).
            const float rx = (v.x - 150.0f) * 0.70710678f + (v.y - 400.0f) * 0.70710678f;
            const float ry = -(v.x - 150.0f) * 0.70710678f + (v.y - 400.0f) * 0.70710678f;
            CHECK(std::fabs(rx) <= 50.5f && std::fabs(ry) <= 50.5f);
        }
    }
    CHECK(red > 0u && blue > 0u && !green.empty());

    // Perspective divide: the near and far edges differ in height.
    float min_x = 1e9f, max_x = -1e9f;
    for (const SkollaUIVertex& v : green) {
        min_x = std::min(min_x, v.x);
        max_x = std::max(max_x, v.x);
    }
    const auto edge_height = [&](float x) {
        float top = 1e9f, bottom = -1e9f;
        for (const SkollaUIVertex& v : green) {
            if (std::fabs(v.x - x) < 0.5f) {
                top = std::min(top, v.y);
                bottom = std::max(bottom, v.y);
            }
        }
        return bottom - top;
    };
    CHECK(std::fabs(edge_height(min_x) - edge_height(max_x)) > 20.0f);
}

void test_ui_binding_survives_destroyed_elements() {
    skolla::SkollaEngine engine(make_config());
    engine.enable_ui(640, 480, 1.0f);
    CHECK(engine.load_ui_document_rml(
        "<rml><body><div id=\"panel\"><button id=\"btn\">x</button></div></body></rml>"));
    CHECK(engine.bind_ui_event("btn", "click"));
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.set_ui_element_text("panel", "<button id=\"btn2\">y</button>"));
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    CHECK(engine.bind_ui_event("btn2", "click")); // prunes the dead binding
    CHECK(engine.set_ui_element_text("panel", "gone"));
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    engine.unload_all_ui_documents();             // UBSan verifies no dead element is touched
}

// The host log callback may call back into the UI: it never runs under its lock.
skolla::ui::UiSystem* g_probe_ui = nullptr;
void reentrant_log(uint32_t /*level*/, const char* message, void* user_data) {
    if (g_probe_ui != nullptr && std::strstr(message, "rmlui") != nullptr) {
        (void)g_probe_ui->stats();
        ++*static_cast<int*>(user_data);
    }
}

void test_log_callback_runs_outside_ui_lock() {
    skolla::ui::UiSystem probe;
    g_probe_ui = &probe;
    int messages = 0;
    SkollaEngineConfig config = make_config();
    config.log_callback = &reentrant_log;
    config.log_user_data = &messages;
    {
        skolla::SkollaEngine engine(config);
        engine.enable_ui(320, 240, 1.0f);
        (void)engine.load_ui_document_rml(
            "<rml><head><style>body{no-such-property: 1;}</style></head><body/></rml>");
    }
    g_probe_ui = nullptr;
    CHECK(messages > 0);
}

// ---------------------------------------------------------------------------
// The C-ABI alone is enough to render the UI and to size it.
// ---------------------------------------------------------------------------
void test_c_abi_ui_textures_viewport_and_state() {
    TempDir dir("skolla_engine_phase4_cabi");
    dir.write("icon.png", png_header(32));
    dir.write("hud.rml",
              "<rml><head><style>body{display:block;margin:0;width:100%;height:100%;font-size:16px;}"
              "img{display:block;width:32px;height:32px;}"
              "div{display:block;width:100%;height:10px;background-color:#f00;}</style></head>"
              "<body><div/><img src=\"icon.png\"/>Hi</body></rml>");
    dir.write("skolla_scene.txt", "ui_document hud.rml\n");
    const std::string root = dir.path.string();
    const SkollaEngineConfig config = make_config(root.c_str());
    void* engine = skolla_engine_create(&config);
    CHECK(engine != nullptr);

    SkollaFrameSnapshot snap{};
    std::vector<uint32_t> textures;
    std::string image_uri;
    uint32_t atlas_lit = 0u;
    uint32_t viewport_w = 0u, viewport_h = 0u, viewport_dp = 0u, state = 0u;
    const auto frame = [&] {
        skolla_engine_step(engine, 0.016f);
        skolla_engine_swap_and_poll(engine, &snap);
        for (uint32_t i = 0; i < snap.command_count; ++i) {
            const SkollaCommand& c = snap.commands[i];
            if (c.type == SKOLLA_CMD_CREATE_TEXTURE) {
                const uint32_t w = c.secondary_id >> 16u;
                const uint32_t h = c.secondary_id & 0xFFFFu;
                if (w == 128u && h == 64u && c.payload + w * h * 4u <= snap.string_arena_size) {
                    textures.push_back(c.handle_id);
                    for (uint32_t p = 0; p < w * h; ++p) {
                        atlas_lit += snap.string_arena[c.payload + p * 4u + 3u] != 0 ? 1u : 0u;
                    }
                }
            } else if (c.type == SKOLLA_CMD_REGISTER_ASSET) {
                textures.push_back(c.handle_id);
                image_uri = snap.string_arena + c.payload;
            } else if (c.type == SKOLLA_CMD_UI_VIEWPORT) {
                viewport_w = c.handle_id;
                viewport_h = c.secondary_id;
                viewport_dp = c.payload;
            } else if (c.type == SKOLLA_CMD_UI_STATE) {
                state = c.handle_id;
            }
        }
    };
    frame();
    const auto widest = [&] {
        float w = 0.0f;
        for (uint32_t i = 0; i < snap.ui_vertex_count; ++i) {
            w = std::max(w, snap.ui_vertices[i].x);
        }
        return w;
    };
    bool all_known = snap.ui_command_count > 0u;
    for (uint32_t i = 0; i < snap.ui_command_count; ++i) {
        const uint32_t id = snap.ui_commands[i].texture_id;
        all_known = all_known &&
                    (id == 0u || std::find(textures.begin(), textures.end(), id) != textures.end());
    }
    const bool initial_ok = all_known && textures.size() == 2u && atlas_lit > 500u &&
                            image_uri == "icon.png" && viewport_w == 1280u && viewport_h == 720u &&
                            viewport_dp == 1000u && std::fabs(widest() - 1280.0f) < 1.0f;

    SkollaInputEvent resize{};
    resize.device_type = SKOLLA_INPUT_VIEWPORT;
    resize.analog_x = 400.0f;
    resize.analog_y = 300.0f;
    resize.code = 2000u;
    const SkollaInputEvent over = make_mouse_move(10.0f, 5.0f);
    skolla_engine_push_input(engine, &resize, 1u, sizeof(SkollaInputEvent));
    skolla_engine_push_input(engine, &over, 1u, sizeof(SkollaInputEvent));
    frame();
    const bool resized_ok = viewport_w == 400u && viewport_h == 300u && viewport_dp == 2000u &&
                            std::fabs(widest() - 400.0f) < 1.0f &&
                            (state & SKOLLA_UI_POINTER_OVER) != 0u;
    skolla_engine_destroy(engine);
    CHECK(initial_ok);
    CHECK(resized_ok);
}

void test_additive_scene_load_and_scene_validation() {
    TempDir dir("skolla_engine_phase4_additive");
    {
        skolla::animation::AnimationSystem exporter;
        const uint32_t chain = exporter.create_skeleton(make_chain_skeleton_desc());
        const uint32_t branched = exporter.create_skeleton(make_branched_skeleton_desc());
        const uint32_t clip = exporter.create_animation(make_rotate_z90_clip());
        CHECK(exporter.save_skeleton_file(chain, dir.file("chain.ozz")));
        CHECK(exporter.save_skeleton_file(branched, dir.file("branched.ozz")));
        CHECK(exporter.save_animation_file(clip, dir.file("spin.ozz")));
    }
    dir.write("a.rml", "<rml><body><button id=\"first\">a</button></body></rml>");
    dir.write("b.rml", "<rml><body><div id=\"second\">b</div></body></rml>");
    dir.write("bones.txt", "# mesh order\ntip\n\nroot\n");
    dir.write("skolla_scene.txt",
              "asset 1 mesh.glb\nskeleton s chain.ozz\nanimation c spin.ozz\nui_document a.rml\n"
              "entity one asset 1 skeleton s anim c\n");
    dir.write("more.txt",
              "asset 1 mesh.glb\nskeleton s branched.ozz\nui_document b.rml\nentity two asset 1 skeleton s\n");
    dir.write("subset.txt", "asset 1 mesh.glb\nskeleton s chain.ozz bones.txt\nentity three asset 1 skeleton s\n");
    // Three joints vs four.
    dir.write("mismatch.txt",
              "asset 1 mesh.glb\nskeleton s branched.ozz\nanimation c spin.ozz\nui_document b.rml\n"
              "entity bad asset 1 skeleton s anim c\n");

    const std::string root = dir.path.string();
    skolla::SkollaEngine engine(make_config(root.c_str()));
    CHECK(engine.bind_ui_event("first", "click"));
    CHECK(skolla::scene::load_scene_file(engine, dir.file("mismatch.txt")) == 0u);
    CHECK(engine.get_ui_element_text("second").empty()); // rolled back

    CHECK(skolla::scene::load_scene_file(engine, dir.file("more.txt")) == 1u);
    CHECK(skolla::scene::load_scene_file(engine, dir.file("subset.txt")) == 1u);
    CHECK(engine.get_ui_element_text("first") == "a");
    CHECK(engine.get_ui_element_text("second") == "b");
    CHECK(engine.step(0.016f) == SKOLLA_OK);
    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.transform_count == 3u);
    CHECK(snap.bone_matrix_count == 3u + 4u + 2u);
    CHECK(engine.animation_stats().skeletons_loaded == 3u);
}

/** @brief Destroying one engine leaves another's font atlas alone. */
void test_ui_atlas_survives_other_engine() {
    auto first = std::make_unique<skolla::SkollaEngine>(make_config());
    skolla::SkollaEngine second(make_config());
    for (skolla::SkollaEngine* engine : {first.get(), &second}) {
        engine->enable_ui(320, 240, 1.0f);
        CHECK(engine->load_ui_document_rml(
            "<rml><head><style>body{display:block;font-size:16px;}</style></head>"
            "<body>Hi</body></rml>"));
        CHECK(engine->step(0.016f) == SKOLLA_OK);
    }
    SkollaFrameSnapshot snap{};
    CHECK(second.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.ui_command_count == 1u);
    const uint32_t atlas = snap.ui_commands[0].texture_id;
    first.reset();
    CHECK(second.step(0.016f) == SKOLLA_OK);
    CHECK(second.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK(snap.command_count == 0u);
    CHECK(snap.ui_command_count == 1u && snap.ui_commands[0].texture_id == atlas);
}

SkollaInputEvent make_pad_button(SkollaGamepadButton button, SkollaInputAction action) {
    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_GAMEPAD;
    ev.code = static_cast<uint32_t>(button);
    ev.action = static_cast<uint32_t>(action);
    return ev;
}

SkollaInputEvent make_stick(float x, float y) {
    SkollaInputEvent ev{};
    ev.device_type = SKOLLA_INPUT_GAMEPAD;
    ev.code = SKOLLA_GP_AXIS_LEFT_STICK;
    ev.action = SKOLLA_INPUT_ACTION_MOVE;
    ev.analog_x = x;
    ev.analog_y = y; // up is positive
    return ev;
}

void test_gamepad_drives_menus_only() {
    skolla::ui::UiSystem ui(800, 600, 1.0f);
    CHECK(ui.load_document_rml(R"(
<rml><head><style>
  body { display: block; width: 100px; height: 40px; }
  button { display: block; position: absolute; left: 600px; top: 500px; width: 80px; height: 30px; }
</style></head><body><button id="hud">Map</button></body></rml>)"));
    UiFrame frame;
    frame.render(ui);
    const auto press = [&](SkollaGamepadButton b) {
        return send(ui, make_pad_button(b, SKOLLA_INPUT_ACTION_PRESS));
    };
    const auto release = [&](SkollaGamepadButton b) {
        return send(ui, make_pad_button(b, SKOLLA_INPUT_ACTION_RELEASE));
    };
    const uint32_t handled = SKOLLA_INPUT_UI_HANDLED;

    // A HUD never takes the gamepad.
    CHECK(press(SKOLLA_GP_DPAD_DOWN) == 0u);
    CHECK(release(SKOLLA_GP_DPAD_DOWN) == 0u);
    CHECK(send(ui, make_stick(0.0f, -1.0f)) == 0u);

    int clicks = 0;
    std::string clicked;
    ui.set_event_callback([&](const std::string&, const std::string& id) {
        ++clicks;
        clicked = id;
    });
    CHECK(ui.load_document_rml(R"(
<rml><head><style>
  body { display: block; position: absolute; left: 0px; top: 0px; width: 400px; height: 400px;
         background-color: #00000080; }
  button, input { display: block; position: absolute; left: 50px; width: 100px; height: 30px;
                  tab-index: auto; }
  #a { top: 50px; } #b { top: 100px; } #c { top: 150px; } #name { top: 200px; }
</style></head><body>
  <button id="a" autofocus>Resume</button>
  <button id="b">Options</button>
  <button id="c">Quit</button>
  <input id="name" type="text" />
</body></rml>)", "menu.rml"));
    CHECK(ui.bind_event("b", "click"));
    frame.render(ui);
    CHECK((ui.input_state() & SKOLLA_UI_NAV_FOCUS) != 0u);
    CHECK(ui.focused_element_id() == "a");

    // The stick deflected before the menu opened stays the game's until centred.
    CHECK(send(ui, make_stick(0.0f, -1.0f)) == 0u);
    CHECK(ui.focused_element_id() == "a");
    CHECK(send(ui, make_stick(0.0f, 0.0f)) == 0u);

    CHECK(press(SKOLLA_GP_DPAD_DOWN) == handled);
    CHECK(release(SKOLLA_GP_DPAD_DOWN) == handled);
    CHECK(ui.focused_element_id() == "b");
    CHECK(press(SKOLLA_GP_SOUTH) == handled);
    CHECK(release(SKOLLA_GP_SOUTH) == handled);
    CHECK(clicks == 1 && clicked == "b");

    CHECK(send(ui, make_stick(0.0f, -0.4f)) == handled); // deflected, below engage
    CHECK(ui.focused_element_id() == "b");
    CHECK(send(ui, make_stick(0.0f, -0.9f)) == handled);
    CHECK(ui.focused_element_id() == "c");
    CHECK(send(ui, make_stick(0.0f, 0.1f)) == 0u); // centred values are never flagged
    CHECK(send(ui, make_stick(0.0f, 0.9f)) == handled);
    CHECK(ui.focused_element_id() == "b");
    CHECK(send(ui, make_stick(0.0f, 0.0f)) == 0u);

    // Holding a direction repeats; the menu keeps it at its edge.
    CHECK(press(SKOLLA_GP_DPAD_UP) == handled);
    CHECK(ui.focused_element_id() == "a");
    CHECK(press(SKOLLA_GP_DPAD_UP) == handled);
    CHECK(release(SKOLLA_GP_DPAD_UP) == handled);
    CHECK(press(SKOLLA_GP_DPAD_DOWN) == handled);
    for (int i = 0; i < 40; ++i) {
        frame.render(ui); // 0.64 s
    }
    CHECK(release(SKOLLA_GP_DPAD_DOWN) == handled);
    CHECK(ui.focused_element_id() == "name");

    // B leaves a text field; otherwise "back" is the game's to decide.
    CHECK((ui.input_state() & SKOLLA_UI_TEXT_FOCUS) != 0u);
    CHECK(press(SKOLLA_GP_EAST) == handled);
    CHECK(release(SKOLLA_GP_EAST) == handled);
    CHECK((ui.input_state() & SKOLLA_UI_TEXT_FOCUS) == 0u);
    CHECK(press(SKOLLA_GP_EAST) == 0u);
    CHECK(release(SKOLLA_GP_EAST) == 0u);
    CHECK(press(SKOLLA_GP_START) == 0u);
    release(SKOLLA_GP_START);

    // Clicking the menu's background keeps the menu; the D-pad returns to it.
    send(ui, make_mouse_move(300.0f, 300.0f));
    send(ui, make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_PRESS));
    send(ui, make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_RELEASE));
    CHECK(press(SKOLLA_GP_DPAD_DOWN) == handled);
    release(SKOLLA_GP_DPAD_DOWN);
    CHECK(ui.focused_element_id() == "a");

    // Clicking the game world gives the gamepad back.
    send(ui, make_mouse_move(700.0f, 300.0f));
    CHECK(send(ui, make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_PRESS)) == 0u);
    send(ui, make_mouse_button(SKOLLA_MOUSE_PRIMARY, SKOLLA_INPUT_ACTION_RELEASE));
    CHECK((ui.input_state() & SKOLLA_UI_NAV_FOCUS) == 0u);
    CHECK(press(SKOLLA_GP_DPAD_DOWN) == 0u);
    CHECK(release(SKOLLA_GP_DPAD_DOWN) == 0u);
    CHECK(clicks == 1);
}

void test_focus_highlight_follows_the_input_device() {
    skolla::ui::UiSystem ui(800, 600, 1.0f);
    CHECK(ui.load_document_rml(R"(
<rml><head><style>
  body { display: block; width: 400px; height: 400px; background-color: #000000; }
  button { display: block; position: absolute; left: 50px; width: 100px; height: 30px;
           tab-index: auto; background-color: #0000ff; }
  button:focus-visible { background-color: #ff0000; }
  #a { top: 50px; } #b { top: 100px; }
</style></head><body><button id="a">Resume</button><button id="b">Quit</button></body></rml>)",
                                "focus.rml"));
    UiFrame frame;
    int clicks = 0;
    ui.set_event_callback([&](const std::string&, const std::string&) { ++clicks; });
    CHECK(ui.bind_event("a", "click"));
    frame.render(ui);
    const auto highlighted = [&] {
        frame.render(ui);
        return std::any_of(frame.vertices.begin(), frame.vertices.end(),
                           [](const SkollaUIVertex& v) { return v.rgba == 0xFF0000FFu; });
    };
    const auto tap_key = [&](SkollaKeyCode key) {
        send(ui, make_key(key, SKOLLA_INPUT_ACTION_PRESS));
        send(ui, make_key(key, SKOLLA_INPUT_ACTION_RELEASE));
    };
    const auto tap_pad = [&](SkollaGamepadButton button) {
        send(ui, make_pad_button(button, SKOLLA_INPUT_ACTION_PRESS));
        send(ui, make_pad_button(button, SKOLLA_INPUT_ACTION_RELEASE));
    };

    // Keyboard or mouse in use: a menu opened from code shows no selection.
    tap_key(SKOLLA_KEY_ESCAPE);
    CHECK(ui.focus_element("a"));
    CHECK(!highlighted());

    // Enter shows it first, and only then activates it.
    tap_key(SKOLLA_KEY_ENTER);
    CHECK(highlighted() && clicks == 0);
    tap_key(SKOLLA_KEY_ENTER);
    CHECK(clicks == 1);

    // Moving the mouse removes the highlight.
    send(ui, make_mouse_move(300.0f, 300.0f));
    CHECK(!highlighted());

    // The gamepad's first press shows it without moving; the next one moves.
    tap_pad(SKOLLA_GP_DPAD_DOWN);
    CHECK(highlighted() && ui.focused_element_id() == "a");
    tap_pad(SKOLLA_GP_DPAD_DOWN);
    CHECK(highlighted() && ui.focused_element_id() == "b");

    // While a gamepad is driving, a focus set from code is shown at once.
    ui.blur_focus();
    CHECK(!highlighted());
    CHECK(ui.focus_element("a"));
    CHECK(highlighted());
}

void test_final_touches_camera_audio_timescale_tint_and_ui_bridge() {
    skolla::SkollaEngine engine(make_config());

    // 1) Camera state in snapshot
    SkollaCameraState cam{};
    cam.px = 2.0f;
    cam.py = 18.0f;
    cam.pz = 12.0f;
    cam.qx = -0.5f;
    cam.qy = 0.0f;
    cam.qz = 0.0f;
    cam.qw = 0.8660254f;
    cam.fov_y_deg = 50.0f;
    cam.near_plane = 0.2f;
    cam.far_plane = 250.0f;
    cam.flags = SKOLLA_CAMERA_ACTIVE;
    engine.set_camera(cam);

    // 2) Entity with tint_rgba
    const entt::entity e = engine.create_entity(skolla::math::TRS{{1.0f, 2.0f, 3.0f}}, 42u);
    engine.registry().get<skolla::Renderable>(e).tint_rgba = 0xFF3366FFu;

    // 3) Audio & host action commands
    engine.play_audio(7u, 101u, SKOLLA_AUDIO_BUS_MUSIC, SKOLLA_AUDIO_PLAY_LOOP, 0.8f, 1.0f);
    engine.control_audio(7u, SKOLLA_AUDIO_PAUSE, 0.0f);
    engine.set_audio_bus_volume(SKOLLA_AUDIO_BUS_SFX, 0.65f, true);
    engine.emit_host_action(SKOLLA_HOST_ACTION_QUIT);

    // 4) UI bubbling events + set_input_value / set_element_class / focus / blur
    engine.enable_ui(800, 600, 1.0f);
    const std::string rml = R"(<rml><head><style>
        body { margin: 0; width: 100%; height: 100%; }
        #btn { position: absolute; left: 10px; top: 10px; width: 120px; height: 40px; tab-index: auto; background-color: #336699; }
        #vol { position: absolute; left: 10px; top: 70px; width: 200px; height: 30px; }
        .hidden { display: none; }
    </style></head><body>
        <button id="btn">Go</button>
        <input id="vol" type="range" min="0" max="100" value="50" />
    </body></rml>)";
    CHECK(engine.load_ui_document_rml(rml, "[test_ft]", true));
    CHECK(engine.set_ui_input_value("vol", "80"));
    CHECK_NEAR(std::stof(engine.get_ui_input_value("vol")), 80.0f, 1e-3f);
    CHECK(engine.set_ui_element_class("btn", "hidden", false));
    CHECK(engine.focus_ui_element("btn"));
    CHECK(engine.get_ui_focused_element_id() == "btn");

    // Step once to lay out UI & drain durable commands
    CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);
    SkollaFrameSnapshot snap{};
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK((snap.camera.flags & SKOLLA_CAMERA_ACTIVE) != 0u);
    CHECK_NEAR(snap.camera.px, 2.0f, 1e-4f);
    CHECK_NEAR(snap.camera.py, 18.0f, 1e-4f);
    CHECK_NEAR(snap.camera.fov_y_deg, 50.0f, 1e-4f);
    CHECK_NEAR(snap.sim_time_scale, 1.0f, 1e-4f);
    CHECK(snap.transform_count == 1u);
    CHECK(snap.transforms[0].tint_rgba == 0xFF3366FFu);

    bool saw_play = false, saw_ctrl = false, saw_bus = false, saw_quit = false;
    for (uint32_t i = 0; i < snap.command_count; ++i) {
        const SkollaCommand& c = snap.commands[i];
        if (c.type == SKOLLA_CMD_AUDIO_PLAY && c.handle_id == 7u && c.secondary_id == 101u) {
            const uint32_t bus = c.payload >> 28u;
            const uint32_t pflags = (c.payload >> 24u) & 0xFu;
            const uint32_t pitch_pct = (c.payload >> 16u) & 0xFFu;
            CHECK(bus == SKOLLA_AUDIO_BUS_MUSIC);
            CHECK((pflags & SKOLLA_AUDIO_PLAY_LOOP) != 0u);
            CHECK(pitch_pct == 100u);
            saw_play = true;
        } else if (c.type == SKOLLA_CMD_AUDIO_CONTROL && c.handle_id == 7u &&
                   c.secondary_id == SKOLLA_AUDIO_PAUSE) {
            saw_ctrl = true;
        } else if (c.type == SKOLLA_CMD_AUDIO_BUS_VOLUME && c.handle_id == SKOLLA_AUDIO_BUS_SFX &&
                   c.secondary_id == 1u && c.payload == 650u) {
            saw_bus = true;
        } else if (c.type == SKOLLA_CMD_HOST_ACTION && c.handle_id == SKOLLA_HOST_ACTION_QUIT) {
            saw_quit = true;
        }
    }
    CHECK(saw_play && saw_ctrl && saw_bus && saw_quit);

    // Click button and verify bubbling WasmUiEventCapture captures it
    SkollaInputEvent clicks[3]{};
    clicks[0].device_type = SKOLLA_INPUT_MOUSE;
    clicks[0].action = SKOLLA_INPUT_ACTION_MOVE;
    clicks[0].analog_x = 40.0f;
    clicks[0].analog_y = 25.0f;
    clicks[1].device_type = SKOLLA_INPUT_MOUSE;
    clicks[1].action = SKOLLA_INPUT_ACTION_PRESS;
    clicks[1].code = SKOLLA_MOUSE_PRIMARY;
    clicks[2].device_type = SKOLLA_INPUT_MOUSE;
    clicks[2].action = SKOLLA_INPUT_ACTION_RELEASE;
    clicks[2].code = SKOLLA_MOUSE_PRIMARY;

    std::vector<SkollaInputEvent> click_vec(clicks, clicks + 3);
    std::vector<SkollaWasmUiEvent> ui_evs;
    engine.ui_system()->process_inputs(click_vec);
    engine.ui_system()->drain_wasm_events(ui_evs);
    bool saw_btn_click = false;
    for (const auto& ev : ui_evs) {
        if (ev.event_type == SKOLLA_WASM_UI_EVENT_CLICK && std::string(ev.element_id) == "btn") {
            saw_btn_click = true;
        }
    }
    CHECK(saw_btn_click);

    // 5) Pause time_scale = 0 freezes physics steps while engine still publishes snapshots
    const entt::entity dyn = engine.create_entity(skolla::math::TRS{{0.0f, 10.0f, 0.0f}}, 99u);
    skolla::RigidBody rb{};
    rb.motion_type = skolla::BodyMotionType::Dynamic;
    skolla::Collider col{};
    CHECK(engine.add_rigid_body(dyn, rb, col));
    engine.set_time_scale(0.0f);
    const uint32_t phys_before = engine.stats().physics_steps;
    for (int i = 0; i < 10; ++i) {
        CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);
    }
    CHECK(engine.stats().physics_steps == phys_before);
    CHECK(engine.swap_and_poll(&snap) == SKOLLA_OK);
    CHECK_NEAR(snap.sim_time_scale, 0.0f, 1e-4f);

    engine.set_time_scale(1.0f);
    for (int i = 0; i < 5; ++i) {
        CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);
    }
    CHECK(engine.stats().physics_steps > phys_before);

    engine.blur_ui_focus();
    CHECK((engine.ui_input_state() & SKOLLA_UI_NAV_FOCUS) == 0u);
}

void test_wasm_ui_events_report_the_control() {
    skolla::SkollaEngine engine(make_config());
    engine.enable_ui(800, 600, 1.0f);
    const std::string rml = R"(<rml><head><style>
        body { margin: 0; width: 100%; height: 100%; }
        div, button, input { display: block; }
        button { position: absolute; left: 0; top: 0; width: 200px; height: 80px; }
        #title { height: 20px; }
        #vol { position: absolute; left: 0; top: 100px; width: 200px; height: 20px; }
    </style></head><body>
        <button id="card"><div id="title">Upgrade</div></button>
        <input id="vol" type="range" min="0" max="100" value="50" />
    </body></rml>)";
    CHECK(engine.load_ui_document_rml(rml, "[test_owner]", true));
    CHECK(engine.step(1.0f / 60.0f) == SKOLLA_OK);

    // A click on a label inside a button is a click on the button.
    std::vector<SkollaInputEvent> input(3);
    input[0].device_type = SKOLLA_INPUT_MOUSE;
    input[0].action = SKOLLA_INPUT_ACTION_MOVE;
    input[0].analog_x = 10.0f;
    input[0].analog_y = 10.0f;
    input[1].device_type = SKOLLA_INPUT_MOUSE;
    input[1].action = SKOLLA_INPUT_ACTION_PRESS;
    input[2].device_type = SKOLLA_INPUT_MOUSE;
    input[2].action = SKOLLA_INPUT_ACTION_RELEASE;
    std::vector<SkollaWasmUiEvent> events;
    engine.ui_system()->process_inputs(input);
    engine.ui_system()->drain_wasm_events(events);
    CHECK(events.size() == 1u);
    CHECK(!events.empty() && std::string(events[0].element_id) == "card");

    // A programmatic write is not a user change.
    events.clear();
    CHECK(engine.set_ui_input_value("vol", "90"));
    engine.ui_system()->drain_wasm_events(events);
    CHECK(events.empty());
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
        {"skeleton_keeps_authoring_joint_order", test_skeleton_keeps_authoring_joint_order},
        {"truncated_archives_are_rejected", test_truncated_archives_are_rejected},
        {"reloaded_clip_does_not_reuse_sampling_cache", test_reloaded_clip_does_not_reuse_sampling_cache},
        {"ui_input_flags_and_ownership", test_ui_input_flags_and_ownership},
        {"engine_input_flags_reach_gameplay_and_overflow", test_engine_input_flags_reach_gameplay_and_overflow},
        {"ui_perspective_and_clip_masks", test_ui_perspective_and_clip_masks},
        {"ui_binding_survives_destroyed_elements", test_ui_binding_survives_destroyed_elements},
        {"log_callback_runs_outside_ui_lock", test_log_callback_runs_outside_ui_lock},
        {"c_abi_ui_textures_viewport_and_state", test_c_abi_ui_textures_viewport_and_state},
        {"additive_scene_load_and_scene_validation", test_additive_scene_load_and_scene_validation},
        {"ui_atlas_survives_other_engine", test_ui_atlas_survives_other_engine},
        {"gamepad_drives_menus_only", test_gamepad_drives_menus_only},
        {"focus_highlight_follows_the_input_device", test_focus_highlight_follows_the_input_device},
        {"final_touches_camera_audio_timescale_tint_and_ui_bridge",
         test_final_touches_camera_audio_timescale_tint_and_ui_bridge},
        {"wasm_ui_events_report_the_control", test_wasm_ui_events_report_the_control},
#if SKOLLA_HAS_THREADS
        {"parallel_rig_evaluation_matches_serial", test_parallel_rig_evaluation_matches_serial},
        {"phase4_concurrent_multi_engine_and_sim_worker", test_phase4_concurrent_multi_engine_and_sim_worker},
#endif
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
