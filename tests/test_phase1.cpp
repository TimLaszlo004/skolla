/**
 * @file test_phase1.cpp
 * @brief Phase 1 console test harness (plan: "minimal console test harness
 *        verifying meta_swap_and_poll outputs valid MetaRenderTransform
 *        arrays").
 *
 * The harness drives the engine through the PUBLIC C-ABI (create / push_input
 * / step / swap_and_poll / destroy) while using internal C++ access only for
 * scene authoring (there is deliberately no per-entity C-ABI) and for
 * reading engine stats.
 *
 * Scene under test:
 *   A (root, pos 10,0,0)                      asset 100
 *   B (child of A, local 0,5,0)               asset 101  -> world 10,5,0
 *   C (child of B, local 0,0,2)               asset 102  -> world 10,5,2
 *   D (root, rot 90 deg Y, scale 2)           asset 103
 *   E (child of D, local 1,0,0)               asset 104  -> world 0,0,-2
 */

#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "core/demo_systems.h"
#include "core/engine.h"
#include "meta_engine/meta_engine_c_api.h"
#include "meta_engine/meta_input_event.h"

using meta::math::Quat;
using meta::math::TRS;
using meta::math::Vec3;

namespace {

int g_failures = 0;

#define CHECK(cond, fmt, ...)                                                  \
    do {                                                                       \
        if (cond) {                                                            \
            std::printf("  [PASS] %s\n", #cond);                               \
        } else {                                                               \
            ++g_failures;                                                      \
            std::printf("  [FAIL] %s:%d: %s -- " fmt "\n", __FILE__, __LINE__, \
                        #cond, ##__VA_ARGS__);                                 \
        }                                                                      \
    } while (0)

bool near(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

const MetaRenderTransform* find_by_asset(const MetaFrameSnapshot& s, uint32_t asset_id) {
    for (uint32_t i = 0; i < s.transform_count; ++i) {
        if (s.transforms[i].asset_id == asset_id) {
            return &s.transforms[i];
        }
    }
    return nullptr;
}

const MetaCommand* find_command(const MetaFrameSnapshot& s, uint32_t type) {
    for (uint32_t i = 0; i < s.command_count; ++i) {
        if (s.commands[i].type == type) {
            return &s.commands[i];
        }
    }
    return nullptr;
}

MetaInputEvent make_event(uint32_t device, uint32_t code, uint32_t action) {
    MetaInputEvent e{};
    e.device_type = device;
    e.code = code;
    e.action = action;
    return e;
}

} // namespace

int main() {
    std::printf("== Phase 1: C-ABI lifecycle ==\n");

    // ---- Null-handle robustness (documented no-ops, must not crash). ----
    meta_engine_step(nullptr, 0.016f);
    meta_engine_push_input(nullptr, nullptr, 0);
    meta_engine_swap_and_poll(nullptr, nullptr);
    CHECK(true, "null-handle calls returned safely");

    void* engine = meta_engine_create(".", 0);
    CHECK(engine != nullptr, "meta_engine_create returned a handle");
    if (engine == nullptr) {
        std::printf("FATAL: cannot continue without an engine.\n");
        return 1;
    }
    auto* impl = static_cast<meta::MetaEngine*>(engine);

    std::printf("== Phase 1: scene authoring (internal C++ path) ==\n");

    const entt::entity a = impl->create_entity(TRS{Vec3{10.0f, 0.0f, 0.0f}}, 100);
    const entt::entity b = impl->create_entity(TRS{Vec3{0.0f, 5.0f, 0.0f}}, 101);
    const entt::entity c = impl->create_entity(TRS{Vec3{0.0f, 0.0f, 2.0f}}, 102);
    const entt::entity d = impl->create_entity(
        TRS{Vec3{}, meta::math::quat_from_axis_angle(Vec3{0.0f, 1.0f, 0.0f}, 1.5707964f),
            Vec3{2.0f, 2.0f, 2.0f}},
        103);
    const entt::entity e = impl->create_entity(TRS{Vec3{1.0f, 0.0f, 0.0f}}, 104);

    impl->attach(a, b);
    impl->attach(b, c);
    impl->attach(d, e);

    CHECK(impl->stats().entities_created == 5, "5 entities created");

    std::printf("== Phase 1: step + swap_and_poll (hot path) ==\n");
    meta_engine_step(engine, 1.0f / 60.0f);

    MetaFrameSnapshot snapshot{};
    meta_engine_swap_and_poll(engine, &snapshot);

    CHECK(snapshot.transform_count == 5, "snapshot exposes 5 transforms, got %u",
          snapshot.transform_count);
    CHECK(snapshot.transforms != nullptr, "transform array pointer is non-null");

    // Every renderable is announced exactly once via META_CMD_INSTANTIATE.
    CHECK(snapshot.command_count == 5, "first frame emits 5 INSTANTIATE commands, got %u",
          snapshot.command_count);
    CHECK(find_command(snapshot, META_CMD_INSTANTIATE) != nullptr,
          "INSTANTIATE commands present");

    const MetaRenderTransform* ta = find_by_asset(snapshot, 100);
    const MetaRenderTransform* tb = find_by_asset(snapshot, 101);
    const MetaRenderTransform* tc = find_by_asset(snapshot, 102);
    const MetaRenderTransform* td = find_by_asset(snapshot, 103);
    const MetaRenderTransform* te = find_by_asset(snapshot, 104);
    CHECK(ta && tb && tc && td && te, "all 5 asset ids found in flat array");

    if (ta && tb && tc && td && te) {
        CHECK(near(ta->px, 10.0f) && near(ta->py, 0.0f) && near(ta->pz, 0.0f),
              "A world position (10,0,0)");
        CHECK(near(tb->px, 10.0f) && near(tb->py, 5.0f) && near(tb->pz, 0.0f),
              "B world position (10,5,0) - hierarchy translation");
        CHECK(near(tc->px, 10.0f) && near(tc->py, 5.0f) && near(tc->pz, 2.0f),
              "C world position (10,5,2) - 2-level hierarchy");
        CHECK(near(td->qw, 0.7071068f) && near(td->qy, 0.7071068f),
              "D world rotation = 90 deg about Y");
        CHECK(near(td->sx, 2.0f) && near(td->sy, 2.0f) && near(td->sz, 2.0f),
              "D world scale (2,2,2)");
        // Parent rotation must reorient the child offset: local (1,0,0)
        // scaled by parent scale 2 and rotated 90 deg about Y lands at
        // (0,0,-2).
        CHECK(near(te->px, 0.0f) && near(te->py, 0.0f) && near(te->pz, -2.0f),
              "E world position (0,0,-2) - rotated + scaled parent offset");
        CHECK(near(te->sx, 2.0f) && near(te->sy, 2.0f) && near(te->sz, 2.0f),
              "E world scale inherits parent scale");
        CHECK(near(te->qw, 0.7071068f) && near(te->qy, 0.7071068f),
              "E world rotation inherits parent rotation");
    }

    std::printf("== Phase 1: double-buffer read/write isolation ==\n");
    // Keep raw read-side pointers across a full step; the engine must be
    // writing frame N+1 into the OTHER buffer (plan rule 4.2).
    const MetaRenderTransform* frame_n_transforms = snapshot.transforms;
    const float frame_n_ax = frame_n_transforms[0].px;
    (void)frame_n_ax;

    const MetaRenderTransform* ta_before = find_by_asset(snapshot, 100);
    const float a_px_before = ta_before ? ta_before->px : -999.0f;

    impl->set_local_transform(a, TRS{Vec3{20.0f, 0.0f, 0.0f}});
    meta_engine_step(engine, 1.0f / 60.0f);

    // The previously polled snapshot must still be intact (engine wrote the
    // other buffer).
    CHECK(snapshot.transforms == frame_n_transforms, "previous snapshot pointers still stable");
    CHECK(near(find_by_asset(snapshot, 100)->px, a_px_before),
          "previous snapshot content unchanged while engine wrote frame N+1");

    MetaFrameSnapshot snapshot2{};
    meta_engine_swap_and_poll(engine, &snapshot2);
    CHECK(snapshot2.transform_count == 5, "second frame still has 5 transforms");
    CHECK(find_by_asset(snapshot2, 100) != nullptr && near(find_by_asset(snapshot2, 100)->px, 20.0f),
          "frame N+1 exposes the moved transform");
    // Second flatten of already-announced entities must not re-emit
    // INSTANTIATE commands.
    CHECK(snapshot2.command_count == 0, "no duplicate INSTANTIATE on second frame, got %u",
          snapshot2.command_count);

    std::printf("== Phase 1: lock-free input queue ==\n");
    MetaInputEvent events[5] = {};
    events[0] = make_event(META_INPUT_KEYBOARD, 65, META_INPUT_ACTION_PRESS);   // 'A' down
    events[1] = make_event(META_INPUT_KEYBOARD, 65, META_INPUT_ACTION_RELEASE); // 'A' up
    events[2] = make_event(META_INPUT_MOUSE, 0, META_INPUT_ACTION_PRESS);
    events[3] = make_event(META_INPUT_MOUSE, 0, META_INPUT_ACTION_MOVE);
    events[4] = make_event(META_INPUT_GAMEPAD, 0, META_INPUT_ACTION_MOVE);
    meta_engine_push_input(engine, events, 5);

    CHECK(impl->stats().inputs_received == 5, "5 events staged");
    meta_engine_step(engine, 1.0f / 60.0f);
    CHECK(impl->stats().inputs_processed == 5, "5 events drained in a single bulk pass");

    // Overflow: queue capacity is 256; pushing 300 into the drained queue
    // must drop exactly 44 (never block the producer).
    std::vector<MetaInputEvent> flood(300, make_event(META_INPUT_KEYBOARD, 1, META_INPUT_ACTION_PRESS));
    meta_engine_push_input(engine, flood.data(), 300);
    CHECK(impl->stats().inputs_dropped == 44, "flood of 300 drops exactly 44 events, got %u",
          impl->stats().inputs_dropped);

    std::printf("== Phase 1: lifecycle destroy commands ==\n");
    // Destroying B must destroy C (subtree) and emit exactly two DESTROY
    // commands with the handles previously announced by INSTANTIATE.
    impl->destroy_entity(b);
    meta_engine_step(engine, 1.0f / 60.0f);
    meta_engine_swap_and_poll(engine, &snapshot2);

    CHECK(snapshot2.transform_count == 3, "3 transforms remain after subtree destroy, got %u",
          snapshot2.transform_count);
    CHECK(find_by_asset(snapshot2, 101) == nullptr && find_by_asset(snapshot2, 102) == nullptr,
          "B and C absent from the render array");
    CHECK(snapshot2.command_count == 2, "subtree destroy emits 2 DESTROY commands, got %u",
          snapshot2.command_count);
    bool destroy_cmds_ok = true;
    for (uint32_t i = 0; i < snapshot2.command_count; ++i) {
        destroy_cmds_ok = destroy_cmds_ok && snapshot2.commands[i].type == META_CMD_DESTROY &&
                          snapshot2.commands[i].handle_id != 0;
    }
    CHECK(destroy_cmds_ok, "DESTROY commands carry valid non-zero handles");
    CHECK(impl->stats().entities_destroyed == 2, "2 entities destroyed");

    std::printf("== Phase 1: childless-root regression ==\n");
    // Regression (caught by the terminal demo): a root with NO HierarchyNode
    // (never had children) must still get local->world propagation. The
    // original bug skipped such roots entirely, freezing any childless
    // entity (players, projectiles) at its spawn transform.
    {
        const entt::entity leaf = impl->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 200);
        meta_engine_step(engine, 1.0f / 60.0f);
        meta_engine_swap_and_poll(engine, &snapshot2);
        const MetaRenderTransform* tl = find_by_asset(snapshot2, 200);
        CHECK(tl != nullptr && near(tl->px, 0.0f) && near(tl->pz, 0.0f),
              "childless root present at spawn position");
        impl->set_local_transform(leaf, TRS{Vec3{5.0f, 0.0f, -3.0f}});
        meta_engine_step(engine, 1.0f / 60.0f);
        meta_engine_swap_and_poll(engine, &snapshot2);
        tl = find_by_asset(snapshot2, 200);
        CHECK(tl != nullptr && near(tl->px, 5.0f) && near(tl->pz, -3.0f),
              "childless root world transform updates from local");
        impl->destroy_entity(leaf);
        meta_engine_step(engine, 1.0f / 60.0f);
        meta_engine_swap_and_poll(engine, &snapshot2);
    }

    std::printf("== Phase 1: interpreted mode (scene file + placeholder systems) ==\n");
    {
        // Author a scene file (the production population path for hosts) in
        // a temp project root, then drive it purely through the C-ABI.
        const std::string root = "/tmp/opencode/metatest";
        std::filesystem::create_directories(root);
        {
            std::ofstream f(root + "/meta_scene.txt");
            f << "# test scene\n"
              << "asset 1 cube_test\n"
              << "asset 2 sphere_test\n"
              << "wave_grid 4 4 1.0 1\n"
              << "entity Star pos 0 5 0 scale 2.0 asset 2\n"
              << "entity Satellite parent Star pos 3 0 0 asset 2 orbit 0.5\n";
        }
        void* engine2 = meta_engine_create(root.c_str(), 0);
        CHECK(engine2 != nullptr, "scene-backed engine created");
        auto* impl2 = static_cast<meta::MetaEngine*>(engine2);

        meta_engine_step(engine2, 1.0f / 60.0f);
        MetaFrameSnapshot s2{};
        meta_engine_swap_and_poll(engine2, &s2);
        CHECK(s2.transform_count == 18, "scene loads 16 wave cubes + star + satellite, got %u",
              s2.transform_count);

        // REGISTER_ASSET commands: 2 assets, names resolved via the string
        // arena (NUL-terminated at path_offset).
        uint32_t register_count = 0;
        bool arena_ok = true;
        for (uint32_t i = 0; i < s2.command_count; ++i) {
            const MetaCommand& cmd = s2.commands[i];
            if (cmd.type != META_CMD_REGISTER_ASSET) {
                continue;
            }
            ++register_count;
            const char* name = s2.string_arena + cmd.path_offset;
            const bool is_cube = cmd.handle_id == 1 && std::strcmp(name, "cube_test") == 0;
            const bool is_sphere = cmd.handle_id == 2 && std::strcmp(name, "sphere_test") == 0;
            arena_ok = arena_ok && (is_cube || is_sphere);
        }
        CHECK(register_count == 2, "2 REGISTER_ASSET commands in first frame, got %u", register_count);
        CHECK(arena_ok, "string arena resolves both asset URIs at their path offsets");
        CHECK(s2.command_count == 2 + 18, "first frame = 2 REGISTER + 18 INSTANTIATE commands");

        // Wave system: center cube at base (-1.5, 0, -1.5) must have the
        // sine-field y computed from the SAME parameters the demo system
        // uses - this proves loader base positions, system update, hierarchy
        // propagation and snapshot flattening end to end.
        const meta::demo::DemoState& ds = impl2->demo_state();
        const float expected_y =
            ds.amplitude * std::sin(0.55f * -1.5f + 0.35f * -1.5f - ds.time * ds.travel_speed);
        const MetaRenderTransform* cube = nullptr;
        for (uint32_t i = 0; i < s2.transform_count; ++i) {
            if (s2.transforms[i].asset_id == 1 && near(s2.transforms[i].px, -1.5f) &&
                near(s2.transforms[i].pz, -1.5f)) {
                cube = &s2.transforms[i];
                break;
            }
        }
        CHECK(cube != nullptr && near(cube->py, expected_y, 1e-3f),
              "wave cube y matches sine field (%.4f vs %.4f)", cube ? cube->py : -999.0f,
              expected_y);

        // Input round trip: forward W (raise amplitude) and step - the demo
        // system consumes the drained batch and the field height grows.
        MetaInputEvent w_press = make_event(META_INPUT_KEYBOARD, meta::demo::keys::kKeyW,
                                             META_INPUT_ACTION_PRESS);
        meta_engine_push_input(engine2, &w_press, 1);
        meta_engine_step(engine2, 1.0f / 60.0f);
        CHECK(impl2->demo_state().amplitude > 1.2f, "input event raised wave amplitude");
        CHECK(impl2->stats().inputs_processed == 1, "scene engine drained the input event");

        // Orbit system + hierarchy: satellite is a CHILD of the star; after
        // one step its local (3,0,0) rotated by angle = speed*dt around the
        // star's (0,5,0) world position.
        meta_engine_swap_and_poll(engine2, &s2);
        // Two steps elapsed since creation: angle = speed * 2*dt, and the
        // star's scale 2.0 multiplies the composed child offset.
        const float angle = 0.5f * (2.0f / 60.0f);
        const float expected_x = 2.0f * 3.0f * std::cos(angle);
        const float expected_z = 2.0f * 3.0f * std::sin(angle);
        const MetaRenderTransform* sat = nullptr;
        for (uint32_t i = 0; i < s2.transform_count; ++i) {
            if (s2.transforms[i].asset_id == 2 && near(s2.transforms[i].py, 5.0f) &&
               !near(s2.transforms[i].px, 0.0f)) {
                sat = &s2.transforms[i];
                break;
            }
        }
        CHECK(sat != nullptr && near(sat->px, expected_x, 1e-3f) &&
                  near(sat->pz, expected_z, 1e-3f),
              "satellite world = star + rotated local orbit offset");

        meta_engine_destroy(engine2);
    }

    std::printf("== Phase 1: stats & teardown ==\n");
    CHECK(impl->stats().steps >= 4, "step counter advanced");
    CHECK(impl->stats().frames_published >= 3, "publish counter advanced");
    CHECK(impl->stats().commands_emitted == 5 + 2 + 1 + 1,
          "9 total commands emitted (5+1 instantiate, 2+1 destroy)");
    CHECK(impl->is_compiled_mode() == false, "engine runs in interpreted mode");
    CHECK(std::strcmp(impl->project_root().c_str(), ".") == 0, "project root stored");

    meta_engine_destroy(engine);
    meta_engine_destroy(nullptr); // documented no-op
    CHECK(true, "engine destroyed cleanly (including null-handle destroy)");

    std::printf("\n%s: %d failure(s)\n", g_failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED",
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
