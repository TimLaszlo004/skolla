/**
 * @file test_phase1.cpp
 * @brief Comprehensive Phase 1 unit, regression, safety, allocation, and
 *        multithreaded concurrency test suite for the Skolla-Game Engine.
 */

#include <atomic>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "core/demo_systems.h"
#include "core/engine.h"
#include "skolla_engine/skolla_engine_c_api.h"
#include "skolla_engine/skolla_input_event.h"
#include "skolla_engine/skolla_pose_event.h"

// Track steady-state heap allocations on non-sanitizer builds.
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#define SKOLLA_TEST_TRACK_ALLOCS 1
namespace {
std::atomic<bool> g_track_allocs{false};
std::atomic<uint64_t> g_alloc_count{0};
// >= 0: that many allocations succeed, then exactly one throws bad_alloc.
std::atomic<int64_t> g_alloc_fail_after{-1};
} // namespace

void* operator new(std::size_t size) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1u, std::memory_order_relaxed);
    }
    if (g_alloc_fail_after.load(std::memory_order_relaxed) >= 0 &&
        g_alloc_fail_after.fetch_sub(1, std::memory_order_relaxed) == 0) {
        throw std::bad_alloc();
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

// noinline: otherwise GCC pairs an inlined free() with operator new and warns.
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

using skolla::math::Quat;
using skolla::math::TRS;
using skolla::math::Vec3;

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

SkollaEngineConfig make_config(const char* root = ".", uint32_t compiled = 0u,
                             SkollaLogCallback cb = nullptr, void* ud = nullptr) {
    SkollaEngineConfig cfg{};
    cfg.abi_version = SKOLLA_ENGINE_ABI_VERSION;
    cfg.struct_size = static_cast<uint32_t>(sizeof(SkollaEngineConfig));
    cfg.project_root_path = root;
    cfg.is_compiled_mode = compiled;
    cfg.log_callback = cb;
    cfg.log_user_data = ud;
    return cfg;
}

const SkollaRenderTransform* find_by_asset(const SkollaFrameSnapshot& s, uint32_t asset_id) {
    for (uint32_t i = 0; i < s.transform_count; ++i) {
        if (s.transforms[i].asset_id == asset_id) {
            return &s.transforms[i];
        }
    }
    return nullptr;
}

const SkollaCommand* find_command(const SkollaFrameSnapshot& s, uint32_t type) {
    for (uint32_t i = 0; i < s.command_count; ++i) {
        if (s.commands[i].type == type) {
            return &s.commands[i];
        }
    }
    return nullptr;
}

SkollaInputEvent make_event(uint32_t device, uint32_t code, uint32_t action, uint32_t instance = 0u) {
    SkollaInputEvent e{};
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
    if (level == SKOLLA_LOG_LEVEL_ERROR) {
        cap->error_count.fetch_add(1u, std::memory_order_relaxed);
    }
}

// Log callback that calls back into the engine from inside the callback.
struct ReentrantSink {
    std::atomic<uint32_t> calls{0};
    void* destroy_on_next_call = nullptr;
};

void reentrant_log_cb(uint32_t /*level*/, const char* /*message*/, void* user_data) {
    auto* sink = static_cast<ReentrantSink*>(user_data);
    sink->calls.fetch_add(1u);
    skolla_engine_step(nullptr, 0.0f); // logs from inside the callback
    const SkollaEngineConfig inner = make_config(".");
    skolla_engine_destroy(skolla_engine_create(&inner));
    if (sink->destroy_on_next_call != nullptr) {
        void* engine = sink->destroy_on_next_call;
        sink->destroy_on_next_call = nullptr;
        skolla_engine_destroy(engine);
    }
}

// Log callback that takes a host lock, but only on one designated thread.
struct HostLockSink {
    std::mutex host_lock;
    std::atomic<std::thread::id> locking_thread{};
    std::atomic<bool> inside{false};
};

void host_lock_log_cb(uint32_t /*level*/, const char* /*message*/, void* user_data) {
    auto* sink = static_cast<HostLockSink*>(user_data);
    if (std::this_thread::get_id() == sink->locking_thread.load()) {
        sink->inside.store(true);
        std::lock_guard<std::mutex> lock(sink->host_lock);
    }
}

} // namespace

int main() {
    std::printf("== 1. C-ABI validation, error codes & ref-counted log callback ==\n");
    {
        CHECK(skolla_engine_create(nullptr) == nullptr, "null config rejected");

        // Create-time ABI mismatch must still route to config.log_callback.
        LogCapture create_cap{};
        SkollaEngineConfig bad_ver = make_config(".", 0u, &capture_log_cb, &create_cap);
        bad_ver.abi_version = 999u;
        CHECK(skolla_engine_create(&bad_ver) == nullptr, "ABI version mismatch rejected");
        CHECK(create_cap.error_count.load() == 1u,
              "create-time ABI error reached config.log_callback");

        SkollaEngineConfig bad_size = make_config();
        bad_size.struct_size = 8u;
        CHECK(skolla_engine_create(&bad_size) == nullptr, "struct_size mismatch rejected");

        CHECK(skolla_engine_step(nullptr, 0.016f) == SKOLLA_ERR_INVALID_ARGUMENT,
              "null engine step returns INVALID_ARGUMENT");
        CHECK(skolla_engine_push_input(nullptr, nullptr, 0, sizeof(SkollaInputEvent)) ==
                  SKOLLA_ERR_INVALID_ARGUMENT,
              "null engine push_input returns INVALID_ARGUMENT");
        CHECK(skolla_engine_push_poses(nullptr, nullptr, 0, sizeof(SkollaPoseEvent)) ==
                  SKOLLA_ERR_INVALID_ARGUMENT,
              "null engine push_poses returns INVALID_ARGUMENT");
        CHECK(skolla_engine_swap_and_poll(nullptr, nullptr) == SKOLLA_ERR_INVALID_ARGUMENT,
              "null engine swap_and_poll returns INVALID_ARGUMENT");

        // Multi-engine ref-counted log sink: destroying one engine must NOT
        // drop logging for a second engine sharing the same (cb, user_data).
        LogCapture cap{};
        SkollaEngineConfig cfg = make_config(nullptr, 0u, &capture_log_cb, &cap);
        void* eng1 = skolla_engine_create(&cfg);
        void* eng2 = skolla_engine_create(&cfg);
        CHECK(eng1 != nullptr && eng2 != nullptr, "two engines created sharing log callback");
        skolla_engine_destroy(eng1);

        const uint32_t before_warn = cap.count.load();
        CHECK(skolla_engine_step(eng2, -1.0f) == SKOLLA_ERR_INVALID_ARGUMENT,
              "negative delta_time rejected");
        CHECK(cap.count.load() > before_warn,
              "log callback remained active for surviving engine after sibling destroy");

        SkollaInputEvent ev = make_event(SKOLLA_INPUT_KEYBOARD, SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_PRESS);
        CHECK(skolla_engine_push_input(eng2, &ev, 1u, 16u) == SKOLLA_ERR_ABI_MISMATCH,
              "input stride mismatch rejected");
        SkollaPoseEvent pose{};
        CHECK(skolla_engine_push_poses(eng2, &pose, 1u, 32u) == SKOLLA_ERR_ABI_MISMATCH,
              "pose stride mismatch rejected");
        CHECK(skolla_engine_step(eng2, std::numeric_limits<float>::quiet_NaN()) ==
                  SKOLLA_ERR_INVALID_ARGUMENT,
              "NaN delta_time rejected");
        CHECK(skolla_engine_step(eng2, std::numeric_limits<float>::infinity()) ==
                  SKOLLA_ERR_INVALID_ARGUMENT,
              "Inf delta_time rejected");

        const Quat bad_q = skolla::math::quat_normalize(
            Quat{std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f, 1.0f});
        CHECK(near(bad_q.x, 0.0f) && near(bad_q.w, 1.0f),
              "quat_normalize falls back to identity on NaN");

        skolla_engine_destroy(eng2);
    }

    std::printf("== 2. Hierarchy propagation, root quat norm, batching & handle correlation ==\n");
    SkollaEngineConfig base_cfg = make_config(".");
    void* engine = skolla_engine_create(&base_cfg);
    CHECK(engine != nullptr, "skolla_engine_create returned a handle");
    if (engine == nullptr) {
        return 1;
    }
    auto* impl = static_cast<skolla::SkollaEngine*>(engine);

    const entt::entity a = impl->create_entity(TRS{Vec3{10.0f, 0.0f, 0.0f}}, 100u);
    const entt::entity b = impl->create_entity(TRS{Vec3{0.0f, 5.0f, 0.0f}}, 101u);
    const entt::entity c = impl->create_entity(TRS{Vec3{0.0f, 0.0f, 2.0f}}, 102u);
    // Unnormalized root quaternion (0, 2, 0, 2) -> must normalize to 90 deg Y!
    const entt::entity d = impl->create_entity(
        TRS{Vec3{}, Quat{0.0f, 2.0f, 0.0f, 2.0f}, Vec3{2.0f, 2.0f, 2.0f}}, 103u);
    const entt::entity e = impl->create_entity(TRS{Vec3{1.0f, 0.0f, 0.0f}}, 104u);
    const entt::entity hidden = impl->create_entity(TRS{Vec3{99.0f, 0.0f, 0.0f}}, 105u, 0u);
    (void)hidden;

    CHECK(impl->attach(a, b), "attach b under a");
    CHECK(impl->attach(b, c), "attach c under b");
    CHECK(impl->attach(d, e), "attach e under d");
    CHECK(!impl->attach(c, a), "3-node cycle rejected");
    CHECK(!impl->attach(b, a), "2-node cycle rejected");
    CHECK(!impl->attach(a, a), "self-cycle rejected");

    CHECK(skolla_engine_step(engine, 1.0f / 60.0f) == SKOLLA_OK, "first step ok");
    SkollaFrameSnapshot snapshot{};
    CHECK(skolla_engine_swap_and_poll(engine, &snapshot) == SKOLLA_OK, "first poll ok");

    CHECK(snapshot.frame_index == 1u, "frame_index is 1");
    CHECK(snapshot.transform_count == 5u, "5 visible transforms (hidden excluded), got %u",
          snapshot.transform_count);
    CHECK(snapshot.batch_count == 5u, "5 distinct asset batches, got %u", snapshot.batch_count);
    CHECK(snapshot.command_count == 6u, "6 INSTANTIATE commands (including hidden), got %u",
          snapshot.command_count);
    CHECK(find_command(snapshot, SKOLLA_CMD_INSTANTIATE) != nullptr, "INSTANTIATE commands present");

    const SkollaRenderTransform* ta = find_by_asset(snapshot, 100u);
    const SkollaRenderTransform* tb = find_by_asset(snapshot, 101u);
    const SkollaRenderTransform* tc = find_by_asset(snapshot, 102u);
    const SkollaRenderTransform* td = find_by_asset(snapshot, 103u);
    const SkollaRenderTransform* te = find_by_asset(snapshot, 104u);
    CHECK(ta && tb && tc && td && te, "all 5 visible assets found");
    if (ta && tb && tc && td && te) {
        CHECK(ta->render_handle != 0u && tb->render_handle != 0u,
              "transforms carry non-zero render_handle");
        CHECK(near(ta->px, 10.0f) && near(ta->py, 0.0f) && near(ta->pz, 0.0f), "A world (10,0,0)");
        CHECK(near(tb->px, 10.0f) && near(tb->py, 5.0f) && near(tb->pz, 0.0f), "B world (10,5,0)");
        CHECK(near(tc->px, 10.0f) && near(tc->py, 5.0f) && near(tc->pz, 2.0f), "C world (10,5,2)");
        CHECK(near(td->qy, 0.7071068f) && near(td->qw, 0.7071068f),
              "unnormalized root quaternion normalized to unit length");
        CHECK(near(te->px, 0.0f) && near(te->py, 0.0f) && near(te->pz, -2.0f),
              "E world (0,0,-2) not distorted by unnormalized root quaternion");
    }

    std::printf("== 3. Triple-buffer isolation, double-step & double-poll durability ==\n");
    {
        SkollaFrameSnapshot repeat_poll{};
        CHECK(skolla_engine_swap_and_poll(engine, &repeat_poll) == SKOLLA_OK, "repeat poll ok");
        CHECK(repeat_poll.frame_index == 1u, "repeat poll stays on frame 1");
        CHECK(repeat_poll.command_count == 0u, "repeat poll never replays old commands");

        const SkollaRenderTransform* frame1_ptr = repeat_poll.transforms;
        const float a_px_frame1 = find_by_asset(repeat_poll, 100u)->px;

        impl->register_asset(777u, "meshes/step2.glb");
        impl->set_local_transform(a, TRS{Vec3{20.0f, 0.0f, 0.0f}});
        CHECK(skolla_engine_step(engine, 1.0f / 60.0f) == SKOLLA_OK, "step 2 ok");

        impl->register_asset(888u, "meshes/step3.glb");
        impl->emit_haptic(2u, SKOLLA_HAPTIC_BOTH, 0.5f, 150u);
        impl->set_local_transform(a, TRS{Vec3{30.0f, 0.0f, 0.0f}});
        CHECK(skolla_engine_step(engine, 1.0f / 60.0f) == SKOLLA_OK, "step 3 ok");

        CHECK(repeat_poll.transforms == frame1_ptr &&
                  near(find_by_asset(repeat_poll, 100u)->px, a_px_frame1),
              "triple buffer preserved frame 1 intact across multiple steps");

        SkollaFrameSnapshot snap3{};
        CHECK(skolla_engine_swap_and_poll(engine, &snap3) == SKOLLA_OK, "poll after double-step ok");
        CHECK(snap3.frame_index == 3u, "jumped cleanly to latest frame 3");
        CHECK(near(find_by_asset(snap3, 100u)->px, 30.0f), "A at latest pos 30");
        CHECK(snap3.command_count == 3u, "all 3 commands from steps 2 & 3 preserved, got %u",
              snap3.command_count);

        bool cmds_ok = (snap3.command_count == 3u) &&
                       snap3.commands[0].type == SKOLLA_CMD_REGISTER_ASSET &&
                       snap3.commands[0].handle_id == 777u &&
                       std::strcmp(snap3.string_arena + snap3.commands[0].payload,
                                   "meshes/step2.glb") == 0 &&
                       snap3.commands[1].type == SKOLLA_CMD_REGISTER_ASSET &&
                       snap3.commands[1].handle_id == 888u &&
                       std::strcmp(snap3.string_arena + snap3.commands[1].payload,
                                   "meshes/step3.glb") == 0 &&
                       snap3.commands[2].type == SKOLLA_CMD_HAPTIC &&
                       snap3.commands[2].handle_id == 2u &&
                       ((snap3.commands[2].secondary_id >> 16u) == SKOLLA_HAPTIC_BOTH) &&
                       snap3.commands[2].payload == 150u;
        CHECK(cmds_ok, "durable FIFO commands, string arena offsets, and packed haptic verified");
    }

    std::printf("== 4. Regression: sibling preservation on destroy & re-parenting ==\n");
    {
        const entt::entity p = impl->create_entity(TRS{Vec3{100.0f, 0.0f, 0.0f}}, 300u);
        const entt::entity s1 = impl->create_entity(TRS{Vec3{1.0f, 0.0f, 0.0f}}, 301u);
        const entt::entity s2 = impl->create_entity(TRS{Vec3{2.0f, 0.0f, 0.0f}}, 302u);
        const entt::entity s3 = impl->create_entity(TRS{Vec3{3.0f, 0.0f, 0.0f}}, 303u);
        impl->attach(p, s1);
        impl->attach(p, s2);
        impl->attach(p, s3);

        impl->destroy_entity(s3);
        const entt::entity s4 = impl->create_entity(TRS{Vec3{4.0f, 0.0f, 0.0f}}, 304u);
        CHECK(impl->attach(p, s4), "attach after destroying first_child succeeds without UB");

        const entt::entity q = impl->create_entity(TRS{Vec3{50.0f, 0.0f, 0.0f}}, 305u);
        CHECK(impl->attach(q, s1), "re-parent s1 from p to q");

        skolla_engine_step(engine, 1.0f / 60.0f);
        SkollaFrameSnapshot s{};
        skolla_engine_swap_and_poll(engine, &s);

        const SkollaRenderTransform* ts1 = find_by_asset(s, 301u);
        const SkollaRenderTransform* ts2 = find_by_asset(s, 302u);
        const SkollaRenderTransform* ts4 = find_by_asset(s, 304u);
        CHECK(ts2 != nullptr && near(ts2->px, 102.0f), "surviving sibling s2 preserved");
        CHECK(ts4 != nullptr && near(ts4->px, 104.0f), "newly attached s4 propagates cleanly");
        CHECK(ts1 != nullptr && near(ts1->px, 51.0f), "re-parented s1 uses q world transform");

        impl->destroy_entity(p);
        impl->destroy_entity(q);
    }

    std::printf("== 5. Zero steady-state heap allocations (10 batches x 100 frames) ==\n");
    {
        SkollaEngineConfig alloc_cfg = make_config(nullptr);
        void* alloc_eng = skolla_engine_create(&alloc_cfg);
        auto* alloc_impl = static_cast<skolla::SkollaEngine*>(alloc_eng);
        for (uint32_t i = 0; i < 100u; ++i) {
            alloc_impl->create_entity(TRS{Vec3{static_cast<float>(i), 0.0f, 0.0f}}, (i % 10u) + 1u);
        }
        // Warm all 3 triple-buffer slots + lookup buckets.
        SkollaFrameSnapshot warm{};
        for (int i = 0; i < 5; ++i) {
            skolla_engine_step(alloc_eng, 1.0f / 60.0f);
            skolla_engine_swap_and_poll(alloc_eng, &warm);
        }
#if SKOLLA_TEST_TRACK_ALLOCS
        g_alloc_count.store(0u, std::memory_order_relaxed);
        g_track_allocs.store(true, std::memory_order_release);
        for (int i = 0; i < 100; ++i) {
            skolla_engine_step(alloc_eng, 1.0f / 60.0f);
            skolla_engine_swap_and_poll(alloc_eng, &warm);
        }
        g_track_allocs.store(false, std::memory_order_release);
        const uint64_t steady_allocs = g_alloc_count.load(std::memory_order_relaxed);
        CHECK(steady_allocs == 0u,
              "zero heap allocations across 100 steady-state frames (10 batches), got %llu",
              static_cast<unsigned long long>(steady_allocs));
#else
        CHECK(warm.batch_count == 10u, "10 batches flattened cleanly under sanitizer build");
#endif
        skolla_engine_destroy(alloc_eng);
    }

    std::printf("== 6. Input & Pose SPSC queues & wave phase continuity ==\n");
    {
        std::vector<SkollaInputEvent> flood(
            skolla::InputQueue::kCapacity + 44u,
            make_event(SKOLLA_INPUT_KEYBOARD, SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_PRESS));
        const SkollaResult res = skolla_engine_push_input(
            engine, flood.data(), static_cast<uint32_t>(flood.size()), sizeof(SkollaInputEvent));
        CHECK(res == SKOLLA_ERR_QUEUE_FULL, "input overflow returns SKOLLA_ERR_QUEUE_FULL");
        CHECK(impl->stats().inputs_dropped == 44u, "input overflow drops exactly 44, got %u",
              impl->stats().inputs_dropped);

        SkollaPoseEvent poses[2]{};
        poses[0].device_instance_id = 0u;
        poses[0].pose_slot = SKOLLA_POSE_LEFT_HAND;
        poses[0].px = -0.3f;
        poses[0].qw = 1.0f;
        poses[0].flags = SKOLLA_POSE_TRACKED;
        poses[1].device_instance_id = 1u;
        poses[1].pose_slot = SKOLLA_POSE_RIGHT_HAND;
        poses[1].px = 0.3f;
        poses[1].qw = 1.0f;
        poses[1].flags = SKOLLA_POSE_TRACKED;

        CHECK(skolla_engine_push_poses(engine, poses, 2u, sizeof(SkollaPoseEvent)) == SKOLLA_OK,
              "2 poses staged");
        skolla_engine_step(engine, 1.0f / 60.0f);
        CHECK(impl->stats().poses_processed == 2u && impl->latest_poses().size() == 2u,
              "2 poses drained in bulk");
        CHECK(near(impl->latest_poses()[1].px, 0.3f), "pose payload preserved");

        // Wave speed continuity after long uptime (Fix 3.7) + PRESS/RELEASE edges.
        SkollaEngineConfig wave_cfg = make_config(nullptr);
        void* w_eng = skolla_engine_create(&wave_cfg);
        auto* w_impl = static_cast<skolla::SkollaEngine*>(w_eng);
        const entt::entity cube = w_impl->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 1u);
        w_impl->registry().emplace<skolla::DemoWave>(cube, Vec3{0.0f, 0.0f, 0.0f});

        // Advance ~600 seconds of simulated uptime.
        for (int i = 0; i < 3000; ++i) {
            skolla_engine_step(w_eng, 0.2f);
        }
        SkollaFrameSnapshot before_s{};
        skolla_engine_swap_and_poll(w_eng, &before_s);
        const float y_before = before_s.transforms[0].py;
        const float speed_before = w_impl->demo_state().travel_speed;

        // Press D for one frame, then release on next frame.
        SkollaInputEvent press_d = make_event(SKOLLA_INPUT_KEYBOARD, SKOLLA_KEY_D, SKOLLA_INPUT_ACTION_PRESS);
        skolla_engine_push_input(w_eng, &press_d, 1u, sizeof(SkollaInputEvent));
        skolla_engine_step(w_eng, 1.0f / 60.0f);
        SkollaFrameSnapshot after_s{};
        skolla_engine_swap_and_poll(w_eng, &after_s);
        const float y_after = after_s.transforms[0].py;
        const float speed_mid = w_impl->demo_state().travel_speed;

        CHECK(std::fabs(y_after - y_before) < 0.2f,
              "wave height changes smoothly on speed bump after 600s uptime (delta=%.4f)",
              static_cast<double>(std::fabs(y_after - y_before)));
        CHECK(speed_mid > speed_before, "PRESS SKOLLA_KEY_D increased travel_speed");

        SkollaInputEvent rel_d = make_event(SKOLLA_INPUT_KEYBOARD, SKOLLA_KEY_D, SKOLLA_INPUT_ACTION_RELEASE);
        skolla_engine_push_input(w_eng, &rel_d, 1u, sizeof(SkollaInputEvent));
        skolla_engine_step(w_eng, 1.0f / 60.0f);
        CHECK(near(w_impl->demo_state().travel_speed, speed_mid),
              "RELEASE SKOLLA_KEY_D stopped further speed increase");

        skolla_engine_destroy(w_eng);
    }

    std::printf("== 7. Scene loader: BOM, comma-decimal locale & transactional rollback ==\n");
    {
        const auto tmp_base = std::filesystem::temp_directory_path() / "skolla_engine_tests";
        const auto good_dir = tmp_base / "good_scene";
        const auto bad_dir = tmp_base / "bad_scene";
        const auto bom_dir = tmp_base / "bom_scene";
        std::filesystem::create_directories(good_dir);
        std::filesystem::create_directories(bad_dir);
        std::filesystem::create_directories(bom_dir);

        {
            std::ofstream f(good_dir / "skolla_scene.txt");
            f << "# valid scene\n"
              << "asset 1 cube_test\n"
              << "asset 2 sphere_test\n"
              << "wave_grid 4 4 1.0 1\n"
              << "entity Star pos 0 5.5 0 scale 2.0 asset 2\n"
              << "entity Satellite parent Star pos 3.25 0 0 asset 2 orbit 0.5\n";
        }
        {
            std::ofstream f(bad_dir / "skolla_scene.txt");
            f << "asset 1 should_rollback\n"
              << "entity ValidBeforeError pos 1 2 3 asset 1\n"
              << "entity BadInt pos 0 0 0 asset -1\n";
        }
        {
            // UTF-8 BOM right before a comment + decimal float positions.
            std::ofstream f(bom_dir / "skolla_scene.txt", std::ios::binary);
            const unsigned char bom[3] = {0xEFu, 0xBBu, 0xBFu};
            f.write(reinterpret_cast<const char*>(bom), 3);
            f << "# BOM-prefixed scene\n"
              << "asset 1 bom_asset\n"
              << "entity BomEnt pos 1.5 2.25 -3.75 asset 1\n";
        }

        const std::string bad_str = bad_dir.string();
        SkollaEngineConfig bad_cfg = make_config(bad_str.c_str());
        void* bad_eng = skolla_engine_create(&bad_cfg);
        skolla_engine_step(bad_eng, 1.0f / 60.0f);
        SkollaFrameSnapshot bad_snap{};
        skolla_engine_swap_and_poll(bad_eng, &bad_snap);
        CHECK(bad_snap.transform_count == 0u && bad_snap.command_count == 0u,
              "malformed scene rolled back completely");
        skolla_engine_destroy(bad_eng);

        // Test BOM + locale-independence (try comma-decimal locales if installed).
        const char* prev_locale = std::setlocale(LC_NUMERIC, nullptr);
        const std::string saved_locale = prev_locale ? prev_locale : "C";
        const char* comma_locales[] = {"hu_HU.UTF-8", "de_DE.UTF-8", "fr_FR.UTF-8"};
        for (const char* loc : comma_locales) {
            if (std::setlocale(LC_NUMERIC, loc) != nullptr) {
                break;
            }
        }

        const std::string bom_str = bom_dir.string();
        SkollaEngineConfig bom_cfg = make_config(bom_str.c_str());
        void* bom_eng = skolla_engine_create(&bom_cfg);
        skolla_engine_step(bom_eng, 1.0f / 60.0f);
        SkollaFrameSnapshot bom_snap{};
        skolla_engine_swap_and_poll(bom_eng, &bom_snap);
        CHECK(bom_snap.transform_count == 1u &&
                  near(bom_snap.transforms[0].px, 1.5f) &&
                  near(bom_snap.transforms[0].py, 2.25f) &&
                  near(bom_snap.transforms[0].pz, -3.75f),
              "UTF-8 BOM + decimal floats loaded cleanly regardless of host locale");
        skolla_engine_destroy(bom_eng);

        std::setlocale(LC_NUMERIC, saved_locale.c_str());

        const std::string good_str = good_dir.string();
        SkollaEngineConfig good_cfg = make_config(good_str.c_str());
        void* good_eng = skolla_engine_create(&good_cfg);
        skolla_engine_step(good_eng, 1.0f / 60.0f);
        SkollaFrameSnapshot good_snap{};
        skolla_engine_swap_and_poll(good_eng, &good_snap);
        CHECK(good_snap.transform_count == 18u && good_snap.batch_count == 2u,
              "valid scene loaded 18 transforms in 2 batches");
        skolla_engine_destroy(good_eng);

        std::error_code ec;
        std::filesystem::remove_all(tmp_base, ec);
    }

    std::printf("== 8. Multithreaded stress test (dead-handle ordering + exact command counts) ==\n");
    {
        SkollaEngineConfig mt_cfg = make_config(nullptr);
        void* mt_eng = skolla_engine_create(&mt_cfg);
        auto* mt_impl = static_cast<skolla::SkollaEngine*>(mt_eng);

        constexpr int kSimSteps = 2000;
        std::atomic<bool> sim_done{false};
        std::atomic<bool> host_ok{true};
        std::atomic<uint32_t> dead_handle_violations{0};
        std::atomic<uint32_t> host_instantiates{0};
        std::atomic<uint32_t> host_destroys{0};

        std::thread producer([&]() {
            SkollaInputEvent batch[4]{};
            for (int i = 0; i < 4; ++i) {
                batch[i] = make_event(SKOLLA_INPUT_KEYBOARD, SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_PRESS);
            }
            SkollaPoseEvent pose{};
            pose.pose_slot = SKOLLA_POSE_HEAD;
            pose.qw = 1.0f;
            pose.flags = SKOLLA_POSE_TRACKED;
            while (!sim_done.load(std::memory_order_acquire)) {
                (void)skolla_engine_push_input(mt_eng, batch, 4u, sizeof(SkollaInputEvent));
                (void)skolla_engine_push_poses(mt_eng, &pose, 1u, sizeof(SkollaPoseEvent));
            }
        });

        std::thread host([&]() {
            uint64_t last_frame = 0u;
            std::unordered_set<uint32_t> dead_handles;
            dead_handles.reserve(kSimSteps);

            auto drain_snap = [&](const SkollaFrameSnapshot& s) {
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
                    if (s.commands[ci].type == SKOLLA_CMD_INSTANTIATE) {
                        host_instantiates.fetch_add(1u, std::memory_order_relaxed);
                    } else if (s.commands[ci].type == SKOLLA_CMD_DESTROY) {
                        dead_handles.insert(s.commands[ci].handle_id);
                        host_destroys.fetch_add(1u, std::memory_order_relaxed);
                    }
                }

                // Ordering invariant (Fix 3.1): a DESTROY command must NEVER
                // arrive ahead of the state frame that removes that entity.
                for (uint32_t ti = 0u; ti < s.transform_count; ++ti) {
                    if (dead_handles.count(s.transforms[ti].render_handle) != 0u) {
                        dead_handle_violations.fetch_add(1u, std::memory_order_relaxed);
                        break;
                    }
                }
            };

            SkollaFrameSnapshot s{};
            while (!sim_done.load(std::memory_order_acquire)) {
                if (skolla_engine_swap_and_poll(mt_eng, &s) == SKOLLA_OK) {
                    drain_snap(s);
                }
            }
            // Final polls after sim stops to drain any last held chunk.
            for (int k = 0; k < 2; ++k) {
                if (skolla_engine_swap_and_poll(mt_eng, &s) == SKOLLA_OK) {
                    drain_snap(s);
                }
            }
        });

        std::vector<entt::entity> live;
        for (int step = 0; step < kSimSteps; ++step) {
            live.push_back(mt_impl->create_entity(
                TRS{Vec3{static_cast<float>(step), 0.0f, 0.0f}},
                static_cast<uint32_t>(step % 4 + 1)));
            if (live.size() > 8u) {
                mt_impl->destroy_entity(live.front());
                live.erase(live.begin());
            }
            (void)skolla_engine_step(mt_eng, 1.0f / 60.0f);
        }
        for (const entt::entity e_live : live) {
            mt_impl->destroy_entity(e_live);
        }
        (void)skolla_engine_step(mt_eng, 1.0f / 60.0f);

        sim_done.store(true, std::memory_order_release);
        producer.join();
        host.join();

        CHECK(host_ok.load(), "multithreaded host observed monotonic frames & valid batches");
        CHECK(dead_handle_violations.load() == 0u,
              "zero DESTROY-ahead-of-state violations, got %u", dead_handle_violations.load());
        CHECK(host_instantiates.load() == static_cast<uint32_t>(kSimSteps),
              "exact durable INSTANTIATE count (%u vs %d)", host_instantiates.load(), kSimSteps);
        CHECK(host_destroys.load() == static_cast<uint32_t>(kSimSteps),
              "exact durable DESTROY count (%u vs %d)", host_destroys.load(), kSimSteps);

        skolla_engine_destroy(mt_eng);
    }

    std::printf("== 9. Allocation failure during create: no leaked sink, no partial scene ==\n");
#if SKOLLA_TEST_TRACK_ALLOCS
    {
        const auto dir = std::filesystem::temp_directory_path() / "skolla_engine_tests_oom";
        std::filesystem::create_directories(dir);
        {
            std::ofstream f(dir / "skolla_scene.txt");
            f << "asset 1 first\n"
              << "entity A asset 1\n"
              << "asset 2 " << std::string(600, 'x') << "\n" // grows the line buffer mid-file
              << "entity B asset 1\n";
        }
        const std::string root = dir.string();
        static LogCapture cap; // static: a leaked sink must not dangle
        const SkollaEngineConfig cfg = make_config(root.c_str(), 0u, &capture_log_cb, &cap);
        uint32_t leaked_sinks = 0u;
        uint32_t partial_scenes = 0u;
        for (int64_t n = 0;; ++n) {
            g_alloc_fail_after.store(n);
            void* eng = skolla_engine_create(&cfg);
            const bool injected = g_alloc_fail_after.exchange(-1) < 0;
            if (eng != nullptr) {
                skolla_engine_step(eng, 1.0f / 60.0f);
                SkollaFrameSnapshot s{};
                skolla_engine_swap_and_poll(eng, &s);
                partial_scenes += (s.transform_count != 0u && s.transform_count != 2u) ? 1u : 0u;
                skolla_engine_destroy(eng);
            }
            // With every engine gone, nothing may still be routed to the callback.
            const uint32_t before = cap.count.load();
            skolla_engine_step(nullptr, 0.0f);
            leaked_sinks += (cap.count.load() != before) ? 1u : 0u;
            if (!injected) {
                break;
            }
        }
        CHECK(leaked_sinks == 0u, "log sink left registered after %u failure points", leaked_sinks);
        CHECK(partial_scenes == 0u, "partial scene committed at %u failure points", partial_scenes);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
#endif

#if SKOLLA_TEST_TRACK_ALLOCS
    std::printf("== 9b. Allocation failure during step & poll: nothing lost or corrupted ==\n");
    {
        LogCapture cap;
        const SkollaEngineConfig cfg = make_config(nullptr, 0u, &capture_log_cb, &cap);

        // poll(): every command must survive a failed poll.
        uint32_t lossy_polls = 0u;
        for (int64_t n = 0;; ++n) {
            void* eng = skolla_engine_create(&cfg);
            auto* im = static_cast<skolla::SkollaEngine*>(eng);
            im->register_asset(1u, "meshes/first_asset.glb");
            skolla_engine_step(eng, 1.0f / 60.0f);
            im->register_asset(2u, "meshes/second_asset.glb");
            skolla_engine_step(eng, 1.0f / 60.0f);

            SkollaFrameSnapshot s{};
            g_alloc_fail_after.store(n);
            const SkollaResult res = skolla_engine_swap_and_poll(eng, &s);
            const bool injected = g_alloc_fail_after.exchange(-1) < 0;
            bool ok = true;
            if (injected) {
                ok = res == SKOLLA_ERR_OUT_OF_MEMORY && s.frame_index == 2u && s.command_count == 0u;
                skolla_engine_swap_and_poll(eng, &s);
            }
            ok = ok && s.command_count == 2u && s.commands[0].handle_id == 1u &&
                 std::strcmp(s.string_arena + s.commands[1].payload,
                             "meshes/second_asset.glb") == 0;
            lossy_polls += ok ? 0u : 1u;
            skolla_engine_destroy(eng);
            if (!injected) {
                break;
            }
        }
        CHECK(lossy_polls == 0u, "commands lost at %u poll() failure points", lossy_polls);

        // step(): 8 new entities (grows the command list) over 2 asset ids, one
        // of them new (grows the batch bucket table).
        uint32_t bad_frames = 0u;
        for (int64_t n = 0;; ++n) {
            void* eng = skolla_engine_create(&cfg);
            auto* im = static_cast<skolla::SkollaEngine*>(eng);
            std::unordered_set<uint32_t> announced;
            SkollaFrameSnapshot s{};
            auto poll = [&] {
                skolla_engine_swap_and_poll(eng, &s);
                for (uint32_t i = 0; i < s.command_count; ++i) {
                    if (s.commands[i].type == SKOLLA_CMD_INSTANTIATE) {
                        announced.insert(s.commands[i].handle_id);
                    }
                }
            };
            im->create_entity(TRS{}, 1u);
            skolla_engine_step(eng, 1.0f / 60.0f);
            poll();
            for (uint32_t i = 0; i < 8u; ++i) {
                im->create_entity(TRS{}, 1u + i % 2u);
            }
            g_alloc_fail_after.store(n);
            skolla_engine_step(eng, 1.0f / 60.0f);
            const bool injected = g_alloc_fail_after.exchange(-1) < 0;
            skolla_engine_step(eng, 1.0f / 60.0f); // the host carries on
            poll();

            bool ok = s.transform_count == 9u && s.batch_count == 2u;
            for (uint32_t i = 0; ok && i < s.transform_count; ++i) {
                ok = announced.count(s.transforms[i].render_handle) != 0u;
            }
            bad_frames += ok ? 0u : 1u;
            skolla_engine_destroy(eng);
            if (!injected) {
                break;
            }
        }
        CHECK(bad_frames == 0u, "bad frame after %u step() failure points", bad_frames);
    }
#endif

    std::printf("== 10. Held keys: paired keys are independent; overflow releases them ==\n");
    {
        const SkollaEngineConfig cfg = make_config(nullptr);
        void* eng = skolla_engine_create(&cfg);
        auto* im = static_cast<skolla::SkollaEngine*>(eng);
        auto key = [&](uint32_t code, uint32_t action) {
            const SkollaInputEvent ev = make_event(SKOLLA_INPUT_KEYBOARD, code, action);
            return skolla_engine_push_input(eng, &ev, 1u, sizeof(SkollaInputEvent));
        };

        key(SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_PRESS);
        key(SKOLLA_KEY_UP, SKOLLA_INPUT_ACTION_PRESS);
        skolla_engine_step(eng, 0.1f);
        key(SKOLLA_KEY_UP, SKOLLA_INPUT_ACTION_RELEASE);
        skolla_engine_step(eng, 0.1f);
        const float amplitude = im->demo_state().amplitude;
        skolla_engine_step(eng, 0.1f);
        CHECK(im->demo_state().amplitude > amplitude, "releasing Up keeps the held W active");
        key(SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_RELEASE);
        skolla_engine_step(eng, 0.1f);

        // Fill the queue behind a PRESS so that the matching RELEASE is dropped.
        key(SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_PRESS);
        const std::vector<SkollaInputEvent> filler(
            skolla::InputQueue::kCapacity - 1u,
            make_event(SKOLLA_INPUT_MOUSE, 0u, SKOLLA_INPUT_ACTION_MOVE));
        skolla_engine_push_input(eng, filler.data(), static_cast<uint32_t>(filler.size()),
                               sizeof(SkollaInputEvent));
        CHECK(key(SKOLLA_KEY_W, SKOLLA_INPUT_ACTION_RELEASE) == SKOLLA_ERR_QUEUE_FULL, "RELEASE dropped");
        skolla_engine_step(eng, 0.1f);
        CHECK(im->demo_state().held_mask == 0u, "held keys released after an overflow");
        skolla_engine_destroy(eng);
    }

    std::printf("== 11. Scene loader: URI whitespace and duplicate asset ids ==\n");
    {
        const auto dir = std::filesystem::temp_directory_path() / "skolla_engine_tests_uri";
        std::filesystem::create_directories(dir);
        const std::string root = dir.string();
        const SkollaEngineConfig cfg = make_config(root.c_str());
        auto write_scene = [&](const char* text) {
            std::ofstream f(dir / "skolla_scene.txt", std::ios::binary);
            f << text;
        };

        write_scene("asset 1 models/My  Big\tRock#2.glb   # comment\r\nentity A asset 1\r\n");
        void* eng = skolla_engine_create(&cfg);
        skolla_engine_step(eng, 1.0f / 60.0f);
        SkollaFrameSnapshot s{};
        skolla_engine_swap_and_poll(eng, &s);
        const SkollaCommand* reg = find_command(s, SKOLLA_CMD_REGISTER_ASSET);
        CHECK(reg != nullptr &&
                  std::strcmp(s.string_arena + reg->payload, "models/My  Big\tRock#2.glb") == 0,
              "URI kept verbatim; trailing comment and CRLF removed");
        skolla_engine_destroy(eng);

        write_scene("asset 1 a.glb\nasset 1 b.glb\nentity A asset 1\n");
        eng = skolla_engine_create(&cfg);
        skolla_engine_step(eng, 1.0f / 60.0f);
        skolla_engine_swap_and_poll(eng, &s);
        CHECK(s.command_count == 0u && s.transform_count == 0u, "duplicate asset id rejects scene");
        skolla_engine_destroy(eng);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::printf("== 11b. Scene loader: accepted and rejected float spellings ==\n");
    {
        const auto dir = std::filesystem::temp_directory_path() / "skolla_engine_tests_float";
        std::filesystem::create_directories(dir);
        const std::string root = dir.string();
        LogCapture cap;
        const SkollaEngineConfig cfg = make_config(root.c_str(), 0u, &capture_log_cb, &cap);
        // Loads one entity at x = `token`; false if the scene was rejected.
        auto load_x = [&](const char* token, float& x) {
            std::ofstream(dir / "skolla_scene.txt") << "entity A pos " << token << " 0 0 asset 1\n";
            void* eng = skolla_engine_create(&cfg);
            skolla_engine_step(eng, 1.0f / 60.0f);
            SkollaFrameSnapshot s{};
            skolla_engine_swap_and_poll(eng, &s);
            const bool loaded = s.transform_count == 1u;
            if (loaded) {
                x = s.transforms[0].px;
            }
            skolla_engine_destroy(eng);
            return loaded;
        };

        const struct {
            const char* token;
            float value;
        } accepted[] = {{"7", 7.0f},       {"-2.5", -2.5f},     {".5", 0.5f},    {"5.", 5.0f},
                        {"1e3", 1000.0f},  {"1.5E+2", 150.0f},  {"25e-1", 2.5f},
                        {"0e-50", 0.0f}};
        for (const auto& spelling : accepted) {
            float x = 0.0f;
            CHECK(load_x(spelling.token, x) && near(x, spelling.value), "'%s' misread",
                  spelling.token);
        }
        for (const char* token : {"+1", "1,5", "1.5f", "1e", "1.2.3", "--1", ".", "0x10", "inf",
                                  "nan", "1e39", "1e-40", "1e-50"}) {
            float x = 0.0f;
            CHECK(!load_x(token, x), "'%s' should be rejected", token);
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    // Last on purpose: a regression here deadlocks (CTest TIMEOUT catches it).
    std::printf("== 12. Log callback: runs unlocked, may re-enter, destroy waits for it ==\n");
    {
        static ReentrantSink reentrant;
        const SkollaEngineConfig cfg = make_config(nullptr, 0u, &reentrant_log_cb, &reentrant);
        void* eng = skolla_engine_create(&cfg);
        CHECK(reentrant.calls.load() == 1u, "nested messages do not recurse into the callback");

        // The stride error is logged and returns without touching the engine again.
        reentrant.destroy_on_next_call = eng;
        const SkollaInputEvent ev{};
        skolla_engine_push_input(eng, &ev, 1u, 16u);
        CHECK(reentrant.destroy_on_next_call == nullptr, "engine destroyed inside its own callback");
        const uint32_t calls = reentrant.calls.load();
        skolla_engine_step(nullptr, 0.0f);
        CHECK(reentrant.calls.load() == calls, "no calls after the engine is destroyed");
    }
    {
        // Thread A: inside the callback, waiting for the host lock.
        // This thread: holds the host lock and calls something that logs.
        static HostLockSink sink;
        const SkollaEngineConfig cfg = make_config(nullptr, 0u, &host_lock_log_cb, &sink);
        void* eng = skolla_engine_create(&cfg);
        std::thread logger;
        {
            std::lock_guard<std::mutex> lock(sink.host_lock);
            logger = std::thread([] {
                sink.locking_thread.store(std::this_thread::get_id());
                skolla_engine_step(nullptr, 0.0f);
            });
            while (!sink.inside.load()) {
                std::this_thread::yield();
            }
            skolla_engine_step(nullptr, 0.0f);
        }
        logger.join();
        CHECK(true, "no deadlock between a host lock and the logger");

        // destroy() must not return while another thread is inside the callback.
        sink.inside.store(false);
        std::atomic<bool> destroyed{false};
        std::thread blocked;
        std::thread destroyer;
        {
            std::lock_guard<std::mutex> lock(sink.host_lock);
            blocked = std::thread([] {
                sink.locking_thread.store(std::this_thread::get_id());
                skolla_engine_step(nullptr, 0.0f);
            });
            while (!sink.inside.load()) {
                std::this_thread::yield();
            }
            destroyer = std::thread([&] {
                skolla_engine_destroy(eng);
                destroyed.store(true);
            });
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            CHECK(!destroyed.load(), "destroy waits for the running callback");
        }
        blocked.join();
        destroyer.join();
        CHECK(destroyed.load(), "destroy completes once the callback returns");
    }

    skolla_engine_destroy(engine);
    skolla_engine_destroy(nullptr);

    std::printf("\n%s: %d failure(s)\n", g_failures == 0 ? "ALL TESTS PASSED" : "TESTS FAILED",
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
