/**
 * @file test_phase1.cpp
 * @brief Comprehensive Phase 1 unit, regression, safety, and concurrency test
 *        suite for the Meta-Game Engine.
 */

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <thread>
#include <vector>

#include "core/demo_systems.h"
#include "core/engine.h"
#include "meta_engine/meta_engine_c_api.h"
#include "meta_engine/meta_input_event.h"
#include "meta_engine/meta_pose_event.h"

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

MetaEngineConfig make_config(const char* root = ".", uint32_t compiled = 0u,
                             MetaLogCallback cb = nullptr, void* ud = nullptr) {
    MetaEngineConfig cfg{};
    cfg.abi_version = META_ENGINE_ABI_VERSION;
    cfg.struct_size = static_cast<uint32_t>(sizeof(MetaEngineConfig));
    cfg.project_root_path = root;
    cfg.is_compiled_mode = compiled;
    cfg.log_callback = cb;
    cfg.log_user_data = ud;
    return cfg;
}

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

MetaInputEvent make_event(uint32_t device, uint32_t code, uint32_t action, uint32_t instance = 0u) {
    MetaInputEvent e{};
    e.device_type = device;
    e.code = code;
    e.action = action;
    e.device_instance_id = instance;
    return e;
}

struct LogCapture {
    std::atomic<uint32_t> count{0};
    std::atomic<uint32_t> error_count{0};
};

void capture_log_cb(uint32_t level, const char* /*message*/, void* user_data) {
    auto* cap = static_cast<LogCapture*>(user_data);
    cap->count.fetch_add(1u, std::memory_order_relaxed);
    if (level == META_LOG_LEVEL_ERROR) {
        cap->error_count.fetch_add(1u, std::memory_order_relaxed);
    }
}

} // namespace

int main() {
    std::printf("== 1. C-ABI validation, error codes & log callback ==\n");
    {
        CHECK(meta_engine_create(nullptr) == nullptr, "null config rejected");

        MetaEngineConfig bad_ver = make_config();
        bad_ver.abi_version = 999u;
        CHECK(meta_engine_create(&bad_ver) == nullptr, "ABI version mismatch rejected");

        MetaEngineConfig bad_size = make_config();
        bad_size.struct_size = 8u;
        CHECK(meta_engine_create(&bad_size) == nullptr, "struct_size mismatch rejected");

        CHECK(meta_engine_step(nullptr, 0.016f) == META_ERR_INVALID_ARGUMENT,
              "null engine step returns INVALID_ARGUMENT");
        CHECK(meta_engine_push_input(nullptr, nullptr, 0, sizeof(MetaInputEvent)) ==
                  META_ERR_INVALID_ARGUMENT,
              "null engine push_input returns INVALID_ARGUMENT");
        CHECK(meta_engine_push_poses(nullptr, nullptr, 0, sizeof(MetaPoseEvent)) ==
                  META_ERR_INVALID_ARGUMENT,
              "null engine push_poses returns INVALID_ARGUMENT");
        CHECK(meta_engine_swap_and_poll(nullptr, nullptr) == META_ERR_INVALID_ARGUMENT,
              "null engine swap_and_poll returns INVALID_ARGUMENT");

        LogCapture cap{};
        MetaEngineConfig cfg = make_config(nullptr, 0u, &capture_log_cb, &cap);
        void* eng = meta_engine_create(&cfg);
        CHECK(eng != nullptr, "engine created with custom log callback");
        CHECK(cap.count.load() >= 1u, "startup warning routed through host log callback");

        MetaInputEvent ev = make_event(META_INPUT_KEYBOARD, 1u, META_INPUT_ACTION_PRESS);
        CHECK(meta_engine_push_input(eng, &ev, 1u, 16u) == META_ERR_ABI_MISMATCH,
              "input stride mismatch rejected");
        MetaPoseEvent pose{};
        CHECK(meta_engine_push_poses(eng, &pose, 1u, 32u) == META_ERR_ABI_MISMATCH,
              "pose stride mismatch rejected");

        CHECK(meta_engine_step(eng, std::numeric_limits<float>::quiet_NaN()) ==
                  META_ERR_INVALID_ARGUMENT,
              "NaN delta_time rejected");
        CHECK(meta_engine_step(eng, std::numeric_limits<float>::infinity()) ==
                  META_ERR_INVALID_ARGUMENT,
              "Inf delta_time rejected");
        CHECK(meta_engine_step(eng, -0.016f) == META_ERR_INVALID_ARGUMENT,
              "negative delta_time rejected");

        // Math NaN safety check.
        const Quat bad_q = meta::math::quat_normalize(
            Quat{std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f, 1.0f});
        CHECK(near(bad_q.x, 0.0f) && near(bad_q.w, 1.0f),
              "quat_normalize falls back to identity on NaN");

        meta_engine_destroy(eng);
    }

    std::printf("== 2. Hierarchy propagation, batching & handle correlation ==\n");
    MetaEngineConfig base_cfg = make_config(".");
    void* engine = meta_engine_create(&base_cfg);
    CHECK(engine != nullptr, "meta_engine_create returned a handle");
    if (engine == nullptr) {
        return 1;
    }
    auto* impl = static_cast<meta::MetaEngine*>(engine);

    const entt::entity a = impl->create_entity(TRS{Vec3{10.0f, 0.0f, 0.0f}}, 100u);
    const entt::entity b = impl->create_entity(TRS{Vec3{0.0f, 5.0f, 0.0f}}, 101u);
    const entt::entity c = impl->create_entity(TRS{Vec3{0.0f, 0.0f, 2.0f}}, 102u);
    const entt::entity d = impl->create_entity(
        TRS{Vec3{}, meta::math::quat_from_axis_angle(Vec3{0.0f, 1.0f, 0.0f}, 1.5707964f),
            Vec3{2.0f, 2.0f, 2.0f}},
        103u);
    const entt::entity e = impl->create_entity(TRS{Vec3{1.0f, 0.0f, 0.0f}}, 104u);
    // Invisible entity: announced on INSTANTIATE, excluded from visible render array.
    const entt::entity hidden = impl->create_entity(TRS{Vec3{99.0f, 0.0f, 0.0f}}, 105u, 0u);
    (void)hidden;

    CHECK(impl->attach(a, b), "attach b under a");
    CHECK(impl->attach(b, c), "attach c under b");
    CHECK(impl->attach(d, e), "attach e under d");

    // Cycle detection checks.
    CHECK(!impl->attach(c, a), "3-node cycle rejected");
    CHECK(!impl->attach(b, a), "2-node cycle rejected");
    CHECK(!impl->attach(a, a), "self-cycle rejected");

    CHECK(meta_engine_step(engine, 1.0f / 60.0f) == META_OK, "first step ok");
    MetaFrameSnapshot snapshot{};
    CHECK(meta_engine_swap_and_poll(engine, &snapshot) == META_OK, "first poll ok");

    CHECK(snapshot.frame_index == 1u, "frame_index is 1");
    CHECK(snapshot.transform_count == 5u, "5 visible transforms (hidden excluded), got %u",
          snapshot.transform_count);
    CHECK(snapshot.batch_count == 5u, "5 distinct asset batches, got %u", snapshot.batch_count);
    CHECK(snapshot.command_count == 6u, "6 INSTANTIATE commands (including hidden), got %u",
          snapshot.command_count);
    CHECK(find_command(snapshot, META_CMD_INSTANTIATE) != nullptr, "INSTANTIATE commands present");

    const MetaRenderTransform* ta = find_by_asset(snapshot, 100u);
    const MetaRenderTransform* tb = find_by_asset(snapshot, 101u);
    const MetaRenderTransform* tc = find_by_asset(snapshot, 102u);
    const MetaRenderTransform* td = find_by_asset(snapshot, 103u);
    const MetaRenderTransform* te = find_by_asset(snapshot, 104u);
    CHECK(ta && tb && tc && td && te, "all 5 visible assets found");
    if (ta && tb && tc && td && te) {
        CHECK(ta->render_handle != 0u && tb->render_handle != 0u,
              "transforms carry non-zero render_handle");
        CHECK(near(ta->px, 10.0f) && near(ta->py, 0.0f) && near(ta->pz, 0.0f), "A world (10,0,0)");
        CHECK(near(tb->px, 10.0f) && near(tb->py, 5.0f) && near(tb->pz, 0.0f), "B world (10,5,0)");
        CHECK(near(tc->px, 10.0f) && near(tc->py, 5.0f) && near(tc->pz, 2.0f), "C world (10,5,2)");
        CHECK(near(te->px, 0.0f) && near(te->py, 0.0f) && near(te->pz, -2.0f),
              "E world (0,0,-2) rotated + scaled");
    }

    std::printf("== 3. Triple-buffer isolation, double-step & double-poll durability ==\n");
    {
        // Double-poll without step: must NOT flip backward or replay commands.
        MetaFrameSnapshot repeat_poll{};
        CHECK(meta_engine_swap_and_poll(engine, &repeat_poll) == META_OK, "repeat poll ok");
        CHECK(repeat_poll.frame_index == 1u, "repeat poll stays on frame 1 (never flips backward)");
        CHECK(repeat_poll.command_count == 0u, "repeat poll never replays old commands");
        CHECK(repeat_poll.transform_count == 5u, "repeat poll retains latest transforms");

        // Double-step before poll: durable commands from BOTH steps survive!
        const MetaRenderTransform* frame1_ptr = repeat_poll.transforms;
        const float a_px_frame1 = find_by_asset(repeat_poll, 100u)->px;

        impl->register_asset(777u, "meshes/step2.glb");
        impl->set_local_transform(a, TRS{Vec3{20.0f, 0.0f, 0.0f}});
        CHECK(meta_engine_step(engine, 1.0f / 60.0f) == META_OK, "step 2 ok");

        impl->register_asset(888u, "meshes/step3.glb");
        impl->emit_haptic(2u, META_HAPTIC_BOTH, 0.5f, 150u);
        impl->set_local_transform(a, TRS{Vec3{30.0f, 0.0f, 0.0f}});
        CHECK(meta_engine_step(engine, 1.0f / 60.0f) == META_OK, "step 3 ok");

        // Host's frame 1 buffer MUST still be completely untouched across 2 steps!
        CHECK(repeat_poll.transforms == frame1_ptr &&
                  near(find_by_asset(repeat_poll, 100u)->px, a_px_frame1),
              "triple buffer preserved frame 1 intact across multiple steps");

        MetaFrameSnapshot snap3{};
        CHECK(meta_engine_swap_and_poll(engine, &snap3) == META_OK, "poll after double-step ok");
        CHECK(snap3.frame_index == 3u, "jumped cleanly to latest frame 3");
        CHECK(near(find_by_asset(snap3, 100u)->px, 30.0f), "A at latest pos 30");
        CHECK(snap3.command_count == 3u, "all 3 commands from steps 2 & 3 preserved, got %u",
              snap3.command_count);

        // Verify FIFO ordering and patched string arena offsets across chunks!
        bool cmds_ok = (snap3.command_count == 3u) &&
                       snap3.commands[0].type == META_CMD_REGISTER_ASSET &&
                       snap3.commands[0].handle_id == 777u &&
                       std::strcmp(snap3.string_arena + snap3.commands[0].payload,
                                   "meshes/step2.glb") == 0 &&
                       snap3.commands[1].type == META_CMD_REGISTER_ASSET &&
                       snap3.commands[1].handle_id == 888u &&
                       std::strcmp(snap3.string_arena + snap3.commands[1].payload,
                                   "meshes/step3.glb") == 0 &&
                       snap3.commands[2].type == META_CMD_HAPTIC &&
                       snap3.commands[2].handle_id == 2u &&
                       ((snap3.commands[2].secondary_id >> 16u) == META_HAPTIC_BOTH) &&
                       snap3.commands[2].payload == 150u;
        CHECK(cmds_ok, "durable FIFO commands, string arena offsets, and packed haptic verified");
    }

    std::printf("== 4. Regression: sibling preservation on destroy & re-parenting ==\n");
    {
        // Parent P with 3 children: S1, S2, S3 (linked S3 -> S2 -> S1).
        const entt::entity p = impl->create_entity(TRS{Vec3{100.0f, 0.0f, 0.0f}}, 300u);
        const entt::entity s1 = impl->create_entity(TRS{Vec3{1.0f, 0.0f, 0.0f}}, 301u);
        const entt::entity s2 = impl->create_entity(TRS{Vec3{2.0f, 0.0f, 0.0f}}, 302u);
        const entt::entity s3 = impl->create_entity(TRS{Vec3{3.0f, 0.0f, 0.0f}}, 303u);
        impl->attach(p, s1);
        impl->attach(p, s2);
        impl->attach(p, s3); // s3 is now first_child

        // Destroy first_child (s3) AND attach a new child s4 — previously crashed
        // and orphaned s2/s1!
        impl->destroy_entity(s3);
        const entt::entity s4 = impl->create_entity(TRS{Vec3{4.0f, 0.0f, 0.0f}}, 304u);
        CHECK(impl->attach(p, s4), "attach after destroying first_child succeeds without UB");

        // Re-parent s1 from p to a new parent q (previously left s1 in roots_!).
        const entt::entity q = impl->create_entity(TRS{Vec3{50.0f, 0.0f, 0.0f}}, 305u);
        CHECK(impl->attach(q, s1), "re-parent s1 from p to q");

        meta_engine_step(engine, 1.0f / 60.0f);
        MetaFrameSnapshot s{};
        meta_engine_swap_and_poll(engine, &s);

        const MetaRenderTransform* ts1 = find_by_asset(s, 301u);
        const MetaRenderTransform* ts2 = find_by_asset(s, 302u);
        const MetaRenderTransform* ts4 = find_by_asset(s, 304u);
        CHECK(ts2 != nullptr && near(ts2->px, 102.0f),
              "surviving sibling s2 preserved after destroying first_child (got %.1f)",
              ts2 ? ts2->px : -1.0f);
        CHECK(ts4 != nullptr && near(ts4->px, 104.0f), "newly attached s4 propagates cleanly");
        CHECK(ts1 != nullptr && near(ts1->px, 51.0f),
              "re-parented s1 uses q world transform, not clobbered as root (got %.1f)",
              ts1 ? ts1->px : -1.0f);

        // Clean up test entities.
        impl->destroy_entity(p);
        impl->destroy_entity(q);
    }

    std::printf("== 5. Input & Pose SPSC queues (batching & overflow) ==\n");
    {
        std::vector<MetaInputEvent> flood(meta::InputQueue::kCapacity + 44u,
                                          make_event(META_INPUT_KEYBOARD, 1u, META_INPUT_ACTION_PRESS));
        const MetaResult res = meta_engine_push_input(engine, flood.data(),
                                                      static_cast<uint32_t>(flood.size()),
                                                      sizeof(MetaInputEvent));
        CHECK(res == META_ERR_QUEUE_FULL, "input overflow returns META_ERR_QUEUE_FULL");
        CHECK(impl->stats().inputs_dropped == 44u, "input overflow drops exactly 44, got %u",
              impl->stats().inputs_dropped);

        MetaPoseEvent poses[2]{};
        poses[0].device_instance_id = 0u;
        poses[0].pose_slot = META_POSE_LEFT_HAND;
        poses[0].px = -0.3f;
        poses[0].qw = 1.0f;
        poses[0].flags = META_POSE_TRACKED;
        poses[1].device_instance_id = 1u;
        poses[1].pose_slot = META_POSE_RIGHT_HAND;
        poses[1].px = 0.3f;
        poses[1].qw = 1.0f;
        poses[1].flags = META_POSE_TRACKED;

        CHECK(meta_engine_push_poses(engine, poses, 2u, sizeof(MetaPoseEvent)) == META_OK,
              "2 poses staged");
        meta_engine_step(engine, 1.0f / 60.0f);
        CHECK(impl->stats().poses_processed == 2u && impl->latest_poses().size() == 2u,
              "2 poses drained in bulk");
        CHECK(near(impl->latest_poses()[1].px, 0.3f), "pose payload preserved");
    }

    std::printf("== 6. Scene loader: valid load & transactional rollback on malformed file ==\n");
    {
        const auto tmp_base = std::filesystem::temp_directory_path() / "meta_engine_tests";
        const auto good_dir = tmp_base / "good_scene";
        const auto bad_dir = tmp_base / "bad_scene";
        std::filesystem::create_directories(good_dir);
        std::filesystem::create_directories(bad_dir);

        {
            std::ofstream f(good_dir / "meta_scene.txt");
            f << "# valid scene\n"
              << "asset 1 cube_test\n"
              << "asset 2 sphere_test\n"
              << "wave_grid 4 4 1.0 1\n"
              << "entity Star pos 0 5 0 scale 2.0 asset 2\n"
              << "entity Satellite parent Star pos 3 0 0 asset 2 orbit 0.5\n";
        }
        {
            std::ofstream f(bad_dir / "meta_scene.txt");
            f << "asset 1 should_rollback\n"
              << "entity ValidBeforeError pos 1 2 3 asset 1\n"
              << "entity BadInt pos 0 0 0 asset -1\n";
        }

        const std::string bad_str = bad_dir.string();
        MetaEngineConfig bad_cfg = make_config(bad_str.c_str());
        void* bad_eng = meta_engine_create(&bad_cfg);
        CHECK(bad_eng != nullptr, "engine created even with malformed scene file");
        meta_engine_step(bad_eng, 1.0f / 60.0f);
        MetaFrameSnapshot bad_snap{};
        meta_engine_swap_and_poll(bad_eng, &bad_snap);
        CHECK(bad_snap.transform_count == 0u && bad_snap.command_count == 0u,
              "malformed scene rolled back completely (0 transforms, 0 commands)");
        meta_engine_destroy(bad_eng);

        const std::string good_str = good_dir.string();
        MetaEngineConfig good_cfg = make_config(good_str.c_str());
        void* good_eng = meta_engine_create(&good_cfg);
        CHECK(good_eng != nullptr, "valid scene engine created");
        meta_engine_step(good_eng, 1.0f / 60.0f);
        MetaFrameSnapshot good_snap{};
        meta_engine_swap_and_poll(good_eng, &good_snap);
        CHECK(good_snap.transform_count == 18u, "18 transforms loaded, got %u",
              good_snap.transform_count);
        CHECK(good_snap.batch_count == 2u, "18 transforms pre-grouped into 2 batches, got %u",
              good_snap.batch_count);
        CHECK(good_snap.batches[0].asset_id == 1u && good_snap.batches[0].transform_count == 16u &&
                  good_snap.batches[1].asset_id == 2u && good_snap.batches[1].transform_count == 2u,
              "batches contiguously slice asset 1 (16) and asset 2 (2)");
        meta_engine_destroy(good_eng);

        std::error_code ec;
        std::filesystem::remove_all(tmp_base, ec);
    }

    std::printf("== 7. Multithreaded stress test (producer + sim + host render) ==\n");
    {
        MetaEngineConfig mt_cfg = make_config(nullptr);
        void* mt_eng = meta_engine_create(&mt_cfg);
        auto* mt_impl = static_cast<meta::MetaEngine*>(mt_eng);

        constexpr int kSimSteps = 400;
        std::atomic<bool> sim_done{false};
        std::atomic<bool> host_ok{true};
        std::atomic<uint32_t> host_instantiates{0};
        std::atomic<uint32_t> host_destroys{0};

        // Thread 1: Input & pose producer.
        std::thread producer([&]() {
            MetaInputEvent batch[4]{};
            for (int i = 0; i < 4; ++i) {
                batch[i] = make_event(META_INPUT_KEYBOARD, meta::demo::keys::kKeyW,
                                      META_INPUT_ACTION_PRESS);
            }
            MetaPoseEvent pose{};
            pose.pose_slot = META_POSE_HEAD;
            pose.qw = 1.0f;
            pose.flags = META_POSE_TRACKED;
            while (!sim_done.load(std::memory_order_acquire)) {
                (void)meta_engine_push_input(mt_eng, batch, 4u, sizeof(MetaInputEvent));
                (void)meta_engine_push_poses(mt_eng, &pose, 1u, sizeof(MetaPoseEvent));
            }
        });

        // Thread 2: Host render / poll loop.
        std::thread host([&]() {
            uint64_t last_frame = 0u;
            auto drain_snap = [&](const MetaFrameSnapshot& s) {
                if (s.frame_index < last_frame) {
                    host_ok.store(false, std::memory_order_relaxed);
                }
                last_frame = s.frame_index;
                uint32_t sum = 0u;
                for (uint32_t bi = 0u; bi < s.batch_count; ++bi) {
                    sum += s.batches[bi].transform_count;
                }
                if (sum != s.transform_count) {
                    host_ok.store(false, std::memory_order_relaxed);
                }
                for (uint32_t ci = 0u; ci < s.command_count; ++ci) {
                    if (s.commands[ci].type == META_CMD_INSTANTIATE) {
                        host_instantiates.fetch_add(1u, std::memory_order_relaxed);
                    } else if (s.commands[ci].type == META_CMD_DESTROY) {
                        host_destroys.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
            };

            MetaFrameSnapshot s{};
            while (!sim_done.load(std::memory_order_acquire)) {
                if (meta_engine_swap_and_poll(mt_eng, &s) == META_OK) {
                    drain_snap(s);
                }
            }
            // Final drain after sim finishes.
            if (meta_engine_swap_and_poll(mt_eng, &s) == META_OK) {
                drain_snap(s);
            }
        });

        // Main thread plays the simulation worker.
        std::vector<entt::entity> live;
        for (int step = 0; step < kSimSteps; ++step) {
            live.push_back(mt_impl->create_entity(TRS{Vec3{static_cast<float>(step), 0.0f, 0.0f}},
                                                  static_cast<uint32_t>(step % 4 + 1)));
            if (live.size() > 16u) {
                mt_impl->destroy_entity(live.front());
                live.erase(live.begin());
            }
            (void)meta_engine_step(mt_eng, 1.0f / 60.0f);
        }
        for (const entt::entity e_live : live) {
            mt_impl->destroy_entity(e_live);
        }
        (void)meta_engine_step(mt_eng, 1.0f / 60.0f);

        sim_done.store(true, std::memory_order_release);
        producer.join();
        host.join();

        CHECK(host_ok.load(), "multithreaded host observed monotonic frames & valid batches");
        CHECK(host_instantiates.load() == static_cast<uint32_t>(kSimSteps),
              "exact durable INSTANTIATE count (%u vs %d)", host_instantiates.load(), kSimSteps);
        CHECK(host_destroys.load() == static_cast<uint32_t>(kSimSteps),
              "exact durable DESTROY count (%u vs %d)", host_destroys.load(), kSimSteps);

        meta_engine_destroy(mt_eng);
    }

    meta_engine_destroy(engine);
    meta_engine_destroy(nullptr);

    std::printf("\n%s: %d failure(s)\n", g_failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED",
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
