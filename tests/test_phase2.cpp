/**
 * @file test_phase2.cpp
 * @brief Comprehensive Phase 2 test suite: Jolt Physics integration, two-way
 *        EnTT<->Jolt sync, fixed-timestep accumulator, 120/144/240 Hz render
 *        interpolation, hierarchy child-on-rigidbody, teleport, determinism,
 *        zero steady-state heap allocations, scene physics loading, and
 *        dedicated simulation worker thread concurrency.
 */

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <string>
#include <thread>
#include <vector>

#include "core/engine.h"
#include "ecs/components.h"
#include "meta_engine/meta_engine_c_api.h"
#include "meta_engine/meta_input_event.h"
#include "meta_engine/meta_pose_event.h"
#include "physics/physics_world.h"

// Track steady-state C++ heap allocations on non-sanitizer builds.
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#define META_TEST_TRACK_ALLOCS 1
namespace {
std::atomic<bool> g_track_allocs{false};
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

using meta::BodyMotionType;
using meta::Collider;
using meta::ColliderShapeType;
using meta::MetaEngine;
using meta::RigidBody;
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

bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

MetaEngineConfig make_config(const char* root = nullptr, uint32_t flags = META_CONFIG_NONE) {
    MetaEngineConfig cfg{};
    cfg.abi_version = META_ENGINE_ABI_VERSION;
    cfg.struct_size = static_cast<uint32_t>(sizeof(MetaEngineConfig));
    cfg.project_root_path = root;
    cfg.is_compiled_mode = 0u;
    cfg.flags = flags;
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

entt::entity spawn_floor(MetaEngine& eng, uint32_t asset_id = 1u) {
    // Top surface sits at y = 0.0 (center at y = -0.5, half-height = 0.5).
    const entt::entity floor = eng.create_entity(TRS{Vec3{0.0f, -0.5f, 0.0f}}, asset_id);
    RigidBody rb{};
    rb.motion_type = BodyMotionType::Static;
    Collider col{};
    col.shape = ColliderShapeType::Box;
    col.half_extents = {50.0f, 0.5f, 50.0f};
    col.friction = 0.6f;
    col.restitution = 0.1f;
    eng.add_rigid_body(floor, rb, col);
    return floor;
}

} // namespace

int main() {
    std::printf("== 1. Gravity free-fall, box/sphere/capsule collisions & resting stability ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);

        (void)spawn_floor(*eng, 1u);

        const entt::entity sphere = eng->create_entity(TRS{Vec3{-2.0f, 5.0f, 0.0f}}, 2u);
        {
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Dynamic;
            rb.mass = 1.0f;
            Collider col{};
            col.shape = ColliderShapeType::Sphere;
            col.half_extents = {0.5f, 0.0f, 0.0f};
            col.restitution = 0.1f;
            eng->add_rigid_body(sphere, rb, col);
        }

        const entt::entity box = eng->create_entity(TRS{Vec3{0.0f, 3.0f, 0.0f}}, 3u);
        {
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Dynamic;
            rb.mass = 2.0f;
            Collider col{};
            col.shape = ColliderShapeType::Box;
            col.half_extents = {0.5f, 0.5f, 0.5f};
            col.restitution = 0.05f;
            eng->add_rigid_body(box, rb, col);
        }

        const entt::entity capsule = eng->create_entity(TRS{Vec3{2.0f, 4.0f, 0.0f}}, 4u);
        {
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Dynamic;
            rb.mass = 1.5f;
            rb.lock_rotation_x = 1u;
            rb.lock_rotation_z = 1u;
            Collider col{};
            col.shape = ColliderShapeType::Capsule;
            col.half_extents = {0.4f, 0.6f, 0.0f}; // radius 0.4, half-cylinder 0.6 -> bottom at -1.0
            eng->add_rigid_body(capsule, rb, col);
        }

        for (int i = 0; i < 180; ++i) {
            meta_engine_step(handle, 1.0f / 60.0f);
        }

        MetaFrameSnapshot snap{};
        meta_engine_swap_and_poll(handle, &snap);
        const MetaRenderTransform* ts = find_by_asset(snap, 2u);
        const MetaRenderTransform* tb = find_by_asset(snap, 3u);
        const MetaRenderTransform* tc = find_by_asset(snap, 4u);
        const meta::physics::PhysicsStats ps = eng->physics_stats();

        CHECK(ps.body_count == 4u, "4 bodies active in Jolt (got %u)", ps.body_count);
        CHECK(ps.contacts_added >= 3u, "floor collisions recorded (got %llu)",
              static_cast<unsigned long long>(ps.contacts_added));
        CHECK(ts != nullptr && near(ts->py, 0.5f, 0.05f),
              "sphere settled on y=0 floor (py=%.4f)", ts ? static_cast<double>(ts->py) : -99.0);
        CHECK(tb != nullptr && near(tb->py, 0.5f, 0.05f),
              "box settled on y=0 floor (py=%.4f)", tb ? static_cast<double>(tb->py) : -99.0);
        CHECK(tc != nullptr && near(tc->py, 1.0f, 0.05f),
              "upright capsule settled on y=0 floor (py=%.4f)",
              tc ? static_cast<double>(tc->py) : -99.0);
        CHECK(eng->stats().physics_steps == 180u, "exact 180 fixed physics steps ran (got %u)",
              eng->stats().physics_steps);

        meta_engine_destroy(handle);
    }

    std::printf("== 2. Restitution bounce, impulse & continuous force kinematics ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});

        const entt::entity e = eng->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 10u);
        RigidBody rb{};
        rb.motion_type = BodyMotionType::Dynamic;
        rb.mass = 2.0f;
        rb.linear_damping = 0.0f;
        rb.allow_sleeping = 0u;
        Collider col{};
        col.shape = ColliderShapeType::Sphere;
        col.half_extents = {0.5f, 0.0f, 0.0f};
        eng->add_rigid_body(e, rb, col);

        // Impulse J = (10, 0, 0) on mass m = 2 -> v = 5 m/s.
        eng->apply_impulse(e, Vec3{10.0f, 0.0f, 0.0f});
        for (int i = 0; i < 60; ++i) {
            meta_engine_step(handle, 1.0f / 60.0f);
        }
        const Vec3 pos_after_impulse = eng->registry().get<meta::WorldTransform>(e).trs.position;
        const Vec3 vel_after_impulse = eng->registry().get<RigidBody>(e).linear_velocity;
        CHECK(near(vel_after_impulse.x, 5.0f, 0.02f), "impulse J/m=5 m/s (got %.4f)",
              static_cast<double>(vel_after_impulse.x));
        CHECK(near(pos_after_impulse.x, 5.0f, 0.05f), "1s at 5 m/s travelled 5m (got %.4f)",
              static_cast<double>(pos_after_impulse.x));

        // Bouncy drop test under gravity.
        eng->set_gravity(Vec3{0.0f, -9.81f, 0.0f});
        const entt::entity floor = eng->create_entity(TRS{Vec3{0.0f, -0.5f, 0.0f}}, 11u);
        {
            RigidBody frb{};
            frb.motion_type = BodyMotionType::Static;
            Collider fcol{};
            fcol.shape = ColliderShapeType::Box;
            fcol.half_extents = {20.0f, 0.5f, 20.0f};
            fcol.restitution = 0.9f;
            eng->add_rigid_body(floor, frb, fcol);
        }
        const entt::entity ball = eng->create_entity(TRS{Vec3{0.0f, 4.0f, 0.0f}}, 12u);
        {
            RigidBody brb{};
            brb.motion_type = BodyMotionType::Dynamic;
            brb.mass = 1.0f;
            brb.linear_damping = 0.0f;
            Collider bcol{};
            bcol.shape = ColliderShapeType::Sphere;
            bcol.half_extents = {0.5f, 0.0f, 0.0f};
            bcol.restitution = 0.9f;
            eng->add_rigid_body(ball, brb, bcol);
        }
        bool bounced_up = false;
        for (int i = 0; i < 90; ++i) {
            meta_engine_step(handle, 1.0f / 60.0f);
            if (eng->registry().get<RigidBody>(ball).linear_velocity.y > 2.0f) {
                bounced_up = true;
                break;
            }
        }
        CHECK(bounced_up, "high-restitution sphere bounced upward off floor");

        meta_engine_destroy(handle);
    }

    std::printf("== 3. Two-way Kinematic -> Dynamic sync (MoveKinematic pusher) ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        (void)spawn_floor(*eng, 1u);

        const entt::entity pusher = eng->create_entity(TRS{Vec3{-3.0f, 0.5f, 0.0f}}, 20u);
        {
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Kinematic;
            Collider col{};
            col.shape = ColliderShapeType::Box;
            col.half_extents = {0.5f, 0.5f, 0.5f};
            eng->add_rigid_body(pusher, rb, col);
        }

        const entt::entity crate = eng->create_entity(TRS{Vec3{0.0f, 0.5f, 0.0f}}, 21u);
        {
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Dynamic;
            rb.mass = 1.0f;
            Collider col{};
            col.shape = ColliderShapeType::Box;
            col.half_extents = {0.5f, 0.5f, 0.5f};
            col.friction = 0.1f;
            eng->add_rigid_body(crate, rb, col);
        }

        // Drive the kinematic pusher deterministically along +X inside fixed step.
        float pusher_x = -3.0f;
        eng->set_fixed_step_callback([&](MetaEngine& engine, float fixed_dt) {
            pusher_x += 4.0f * fixed_dt;
            engine.set_local_transform(pusher, TRS{Vec3{pusher_x, 0.5f, 0.0f}});
        });

        for (int i = 0; i < 90; ++i) {
            meta_engine_step(handle, 1.0f / 60.0f);
        }

        const float crate_x = eng->registry().get<meta::WorldTransform>(crate).trs.position.x;
        const float final_pusher_x =
            eng->registry().get<meta::WorldTransform>(pusher).trs.position.x;
        CHECK(crate_x > 2.5f && crate_x >= final_pusher_x + 0.9f,
              "kinematic pusher shoved dynamic crate cleanly (pusher=%.3f, crate=%.3f)",
              static_cast<double>(final_pusher_x), static_cast<double>(crate_x));

        meta_engine_destroy(handle);
    }

    std::printf("== 4. High-Hz (120/144/240 Hz) smooth TRS render interpolation ==\n");
    {
        auto verify_hz = [](double host_hz, const char* label) {
            const MetaEngineConfig cfg = make_config();
            void* handle = meta_engine_create(&cfg);
            auto* eng = static_cast<MetaEngine*>(handle);
            eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});

            const entt::entity body = eng->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 30u);
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Dynamic;
            rb.mass = 1.0f;
            rb.linear_damping = 0.0f;
            rb.angular_damping = 0.0f;
            rb.allow_sleeping = 0u;
            rb.linear_velocity = {60.0f, 0.0f, 0.0f}; // +1.0 m per 60 Hz step
            rb.angular_velocity = {0.0f, 3.0f, 0.0f};
            Collider col{};
            col.shape = ColliderShapeType::Sphere;
            col.half_extents = {0.5f, 0.0f, 0.0f};
            eng->add_rigid_body(body, rb, col);

            const float dt = static_cast<float>(1.0 / host_hz);
            const float expected_delta = static_cast<float>(60.0 / host_hz);
            MetaFrameSnapshot snap{};

            // Warm past the initial 1-tick interpolation latency window.
            for (int i = 0; i < 8; ++i) {
                meta_engine_step(handle, dt);
                meta_engine_swap_and_poll(handle, &snap);
            }

            float prev_x = find_by_asset(snap, 30u)->px;
            float max_err = 0.0f;
            bool monotonic = true;
            for (int i = 0; i < 48; ++i) {
                meta_engine_step(handle, dt);
                meta_engine_swap_and_poll(handle, &snap);
                const float x = find_by_asset(snap, 30u)->px;
                const float dx = x - prev_x;
                if (dx <= 0.0f) {
                    monotonic = false;
                }
                const float err = std::fabs(dx - expected_delta);
                if (err > max_err) {
                    max_err = err;
                }
                prev_x = x;
            }

            CHECK(monotonic && max_err < 1e-3f,
                  "%s smooth interpolation (expected dx=%.5f, max_err=%.6f)", label,
                  static_cast<double>(expected_delta), static_cast<double>(max_err));

            meta_engine_destroy(handle);
        };

        verify_hz(120.0, "120 Hz");
        verify_hz(144.0, "144 Hz");
        verify_hz(240.0, "240 Hz");

        // Verify disabling interpolation outputs exact latest WorldTransform.
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        eng->set_interpolation_enabled(false);
        const entt::entity e = eng->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 31u);
        RigidBody rb{};
        rb.motion_type = BodyMotionType::Dynamic;
        rb.linear_damping = 0.0f;
        rb.linear_velocity = {60.0f, 0.0f, 0.0f};
        Collider col{};
        col.shape = ColliderShapeType::Sphere;
        col.half_extents = {0.5f, 0.0f, 0.0f};
        eng->add_rigid_body(e, rb, col);

        meta_engine_step(handle, 1.0f / 60.0f);
        MetaFrameSnapshot snap{};
        meta_engine_swap_and_poll(handle, &snap);
        CHECK(near(find_by_asset(snap, 31u)->px, 1.0f, 1e-2f),
              "interpolation disabled returns exact latest WorldTransform (px=%.4f)",
              static_cast<double>(find_by_asset(snap, 31u)->px));
        meta_engine_destroy(handle);
    }

    std::printf("== 5. Hierarchy child on dynamic RigidBody + Teleport without streak ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});

        const entt::entity hull = eng->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 40u);
        const entt::entity turret = eng->create_entity(TRS{Vec3{0.0f, 2.0f, 0.0f}}, 41u);
        eng->attach(hull, turret);

        RigidBody rb{};
        rb.motion_type = BodyMotionType::Dynamic;
        rb.linear_damping = 0.0f;
        rb.allow_sleeping = 0u;
        rb.linear_velocity = {60.0f, 0.0f, 0.0f};
        Collider col{};
        col.shape = ColliderShapeType::Box;
        col.half_extents = {0.5f, 0.5f, 0.5f};
        eng->add_rigid_body(hull, rb, col);

        // Step at 120 Hz and verify turret tracks hull + (0, 2, 0) on every frame.
        MetaFrameSnapshot snap{};
        bool child_in_lockstep = true;
        for (int i = 0; i < 20; ++i) {
            meta_engine_step(handle, 1.0f / 120.0f);
            meta_engine_swap_and_poll(handle, &snap);
            const MetaRenderTransform* th = find_by_asset(snap, 40u);
            const MetaRenderTransform* tt = find_by_asset(snap, 41u);
            if (!th || !tt || !near(tt->px, th->px, 1e-3f) ||
                !near(tt->py, th->py + 2.0f, 1e-3f)) {
                child_in_lockstep = false;
            }
        }
        CHECK(child_in_lockstep, "child entity interpolates in exact lockstep with dynamic parent");

        // Teleport mid-accumulator (dt = 1/120 -> alpha = 0.5) must NOT streak!
        eng->teleport_body(hull, TRS{Vec3{100.0f, 50.0f, -20.0f}});
        meta_engine_step(handle, 1.0f / 120.0f);
        meta_engine_swap_and_poll(handle, &snap);
        const MetaRenderTransform* th = find_by_asset(snap, 40u);
        const MetaRenderTransform* tt = find_by_asset(snap, 41u);
        CHECK(th != nullptr && near(th->px, 100.0f, 1.5f) && near(th->py, 50.0f, 0.1f) &&
                  near(th->pz, -20.0f, 0.1f),
              "teleport snapped parent without interpolation streak (px=%.2f, py=%.2f, pz=%.2f)",
              th ? static_cast<double>(th->px) : -1.0, th ? static_cast<double>(th->py) : -1.0,
              th ? static_cast<double>(th->pz) : -1.0);
        CHECK(tt != nullptr && near(tt->px, th->px, 1e-2f) && near(tt->py, 52.0f, 0.1f),
              "teleport snapped child subtree without streak");

        // Detach child removes PrevWorldTransform cleanly.
        eng->detach(turret);
        CHECK(!eng->registry().all_of<meta::PrevWorldTransform>(turret),
              "detaching non-physics child removes PrevWorldTransform");

        meta_engine_destroy(handle);
    }

    std::printf("== 6. Automatic Jolt body cleanup on destroy_entity ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);

        std::vector<entt::entity> entities;
        for (int i = 0; i < 50; ++i) {
            const entt::entity e =
                eng->create_entity(TRS{Vec3{static_cast<float>(i) * 2.0f, 5.0f, 0.0f}}, 50u);
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Dynamic;
            Collider col{};
            col.shape = ColliderShapeType::Box;
            col.half_extents = {0.4f, 0.4f, 0.4f};
            eng->add_rigid_body(e, rb, col);
            entities.push_back(e);
        }
        meta_engine_step(handle, 1.0f / 60.0f);
        CHECK(eng->physics_stats().body_count == 50u, "50 Jolt bodies spawned");

        for (int i = 0; i < 30; ++i) {
            eng->destroy_entity(entities[static_cast<size_t>(i)]);
        }
        CHECK(eng->physics_stats().body_count == 20u,
              "30 Jolt bodies automatically destroyed (remaining=%u)",
              eng->physics_stats().body_count);

        meta_engine_step(handle, 1.0f / 60.0f);
        for (int i = 30; i < 50; ++i) {
            eng->destroy_entity(entities[static_cast<size_t>(i)]);
        }
        CHECK(eng->physics_stats().body_count == 0u, "all 50 Jolt bodies cleaned up");
        meta_engine_step(handle, 1.0f / 60.0f);

        meta_engine_destroy(handle);
    }

    std::printf("== 7. Cross-rate fixed-timestep determinism (60 Hz vs 120 Hz) ==\n");
    {
        auto run_sim = [](int steps, float dt) -> std::vector<Vec3> {
            const MetaEngineConfig cfg = make_config();
            void* handle = meta_engine_create(&cfg);
            auto* eng = static_cast<MetaEngine*>(handle);

            // Use deterministic single-threaded job system or default Jolt deterministic pool.
            meta::physics::PhysicsWorldConfig pcfg{};
            pcfg.worker_threads = 2u;
            eng->enable_physics(pcfg);

            (void)spawn_floor(*eng, 1u);
            std::vector<entt::entity> boxes;
            for (int i = 0; i < 6; ++i) {
                const entt::entity e = eng->create_entity(
                    TRS{Vec3{static_cast<float>(i % 2) * 0.25f, 1.0f + static_cast<float>(i) * 1.1f,
                             0.0f}},
                    60u + static_cast<uint32_t>(i));
                RigidBody rb{};
                rb.motion_type = BodyMotionType::Dynamic;
                rb.mass = 1.0f;
                Collider col{};
                col.shape = ColliderShapeType::Box;
                col.half_extents = {0.5f, 0.5f, 0.5f};
                eng->add_rigid_body(e, rb, col);
                boxes.push_back(e);
            }

            for (int s = 0; s < steps; ++s) {
                meta_engine_step(handle, dt);
            }

            std::vector<Vec3> positions;
            for (const entt::entity e : boxes) {
                positions.push_back(eng->registry().get<meta::WorldTransform>(e).trs.position);
            }
            meta_engine_destroy(handle);
            return positions;
        };

        const std::vector<Vec3> pos_60 = run_sim(60, 1.0f / 60.0f);
        const std::vector<Vec3> pos_120 = run_sim(120, 1.0f / 120.0f);
        bool bit_identical = (pos_60.size() == pos_120.size());
        for (size_t i = 0; bit_identical && i < pos_60.size(); ++i) {
            if (std::memcmp(&pos_60[i], &pos_120[i], sizeof(Vec3)) != 0) {
                bit_identical = false;
            }
        }
        CHECK(bit_identical,
              "60 Hz and 120 Hz runs produced bit-identical fixed-step WorldTransforms");
    }

    std::printf("== 8. Zero steady-state heap allocations during colliding physics ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        (void)spawn_floor(*eng, 1u);

        for (int i = 0; i < 16; ++i) {
            const float x = static_cast<float>((i % 4) - 2) * 1.2f;
            const float z = static_cast<float>((i / 4) - 2) * 1.2f;
            const entt::entity e = eng->create_entity(TRS{Vec3{x, 2.0f + static_cast<float>(i % 3), z}},
                                                      70u + static_cast<uint32_t>(i % 2));
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Dynamic;
            rb.allow_sleeping = 0u; // keep bodies actively simulated
            Collider col{};
            col.shape = (i % 2 == 0) ? ColliderShapeType::Box : ColliderShapeType::Sphere;
            col.half_extents = {0.45f, 0.45f, 0.45f};
            eng->add_rigid_body(e, rb, col);
        }

        // Warm triple buffers, Jolt broadphase, and contact caches.
        MetaFrameSnapshot warm{};
        for (int i = 0; i < 30; ++i) {
            meta_engine_step(handle, 1.0f / 120.0f);
            meta_engine_swap_and_poll(handle, &warm);
        }

#if META_TEST_TRACK_ALLOCS
        const uint64_t fallbacks_before = eng->physics_stats().temp_allocator_fallbacks;
        g_alloc_count.store(0u, std::memory_order_relaxed);
        g_track_allocs.store(true, std::memory_order_release);
        for (int i = 0; i < 100; ++i) {
            meta_engine_step(handle, 1.0f / 120.0f);
            meta_engine_swap_and_poll(handle, &warm);
        }
        g_track_allocs.store(false, std::memory_order_release);
        const uint64_t cpp_allocs = g_alloc_count.load(std::memory_order_relaxed);
        const uint64_t temp_fallbacks =
            eng->physics_stats().temp_allocator_fallbacks - fallbacks_before;
        CHECK(cpp_allocs == 0u && temp_fallbacks == 0u,
              "zero steady-state engine allocs & temp fallbacks across 100 colliding physics frames "
              "(cpp=%llu, temp_fallbacks=%llu)",
              static_cast<unsigned long long>(cpp_allocs),
              static_cast<unsigned long long>(temp_fallbacks));
#else
        CHECK(warm.transform_count == 17u,
              "17 colliding physics entities stepped cleanly under sanitizer build");
#endif
        meta_engine_destroy(handle);
    }

    std::printf("== 9. Scene loader physics directives & transactional rollback ==\n");
    {
        const auto dir = std::filesystem::temp_directory_path() / "meta_engine_phase2_scene";
        std::filesystem::create_directories(dir);
        const std::string root = dir.string();

        // Valid physics scene
        {
            std::ofstream f(dir / "meta_scene.txt");
            f << "gravity 0 -10 0\n"
              << "asset 1 floor_mesh\n"
              << "asset 2 ball_mesh\n"
              << "entity Floor pos 0 -0.5 0 asset 1 body static collider box 20 0.5 20 friction 0.5\n"
              << "entity Ball  pos 0 4.0 0 asset 2 body dynamic mass 2.0 collider sphere 0.5 restitution 0.3\n";
        }
        {
            const MetaEngineConfig cfg = make_config(root.c_str());
            void* handle = meta_engine_create(&cfg);
            auto* eng = static_cast<MetaEngine*>(handle);
            for (int i = 0; i < 120; ++i) {
                meta_engine_step(handle, 1.0f / 60.0f);
            }
            MetaFrameSnapshot snap{};
            meta_engine_swap_and_poll(handle, &snap);
            const MetaRenderTransform* ball = find_by_asset(snap, 2u);
            CHECK(eng->physics_stats().body_count == 2u && near(eng->gravity().y, -10.0f) &&
                      ball != nullptr && near(ball->py, 0.5f, 0.05f),
                  "scene loader spawned physics bodies & ball landed on floor (py=%.3f)",
                  ball ? static_cast<double>(ball->py) : -99.0);
            meta_engine_destroy(handle);
        }

        // Malformed physics directive -> full rollback
        {
            std::ofstream f(dir / "meta_scene.txt");
            f << "asset 1 ok_mesh\n"
              << "entity Good pos 0 1 0 asset 1 body dynamic mass 1.0 collider sphere 0.5\n"
              << "entity Bad  pos 0 2 0 asset 1 body dynamic mass -5.0\n";
        }
        {
            const MetaEngineConfig cfg = make_config(root.c_str());
            void* handle = meta_engine_create(&cfg);
            auto* eng = static_cast<MetaEngine*>(handle);
            meta_engine_step(handle, 1.0f / 60.0f);
            MetaFrameSnapshot snap{};
            meta_engine_swap_and_poll(handle, &snap);
            CHECK(snap.transform_count == 0u && eng->physics_stats().body_count == 0u,
                  "malformed physics scene rolled back completely");
            meta_engine_destroy(handle);
        }

        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::printf("== 10. Dedicated simulation worker thread (C-ABI flag + concurrent physics) ==\n");
    {
        // Reject unknown config flags.
        MetaEngineConfig bad_cfg = make_config(nullptr, 1u << 15);
        CHECK(meta_engine_create(&bad_cfg) == nullptr, "unsupported config flags rejected");

        // Test A: C-ABI META_CONFIG_ASYNC_SIM_THREAD flag
        const MetaEngineConfig async_cfg = make_config(nullptr, META_CONFIG_ASYNC_SIM_THREAD);
        void* async_eng = meta_engine_create(&async_cfg);
        CHECK(async_eng != nullptr, "async sim worker engine created via C-ABI flag");
        CHECK(meta_engine_step(async_eng, 1.0f / 60.0f) == META_ERR_INVALID_ARGUMENT,
              "direct meta_engine_step rejected while async sim worker is running");

        MetaFrameSnapshot snap{};
        uint64_t last_frame = 0u;
        bool monotonic = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (last_frame < 6u && std::chrono::steady_clock::now() < deadline) {
            MetaInputEvent ev{};
            ev.device_type = META_INPUT_KEYBOARD;
            ev.code = META_KEY_W;
            ev.action = META_INPUT_ACTION_PRESS;
            (void)meta_engine_push_input(async_eng, &ev, 1u, sizeof(MetaInputEvent));
            if (meta_engine_swap_and_poll(async_eng, &snap) == META_OK) {
                if (snap.frame_index < last_frame) {
                    monotonic = false;
                }
                last_frame = snap.frame_index;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(monotonic && last_frame >= 6u,
              "C-ABI async worker advanced frames concurrently (frame_index=%llu)",
              static_cast<unsigned long long>(last_frame));
        meta_engine_destroy(async_eng);

        // Test B: Physics world running on dedicated worker thread with concurrent host polling
        const MetaEngineConfig phys_cfg = make_config();
        void* phys_handle = meta_engine_create(&phys_cfg);
        auto* phys_eng = static_cast<MetaEngine*>(phys_handle);
        (void)spawn_floor(*phys_eng, 1u);
        const entt::entity falling = phys_eng->create_entity(TRS{Vec3{0.0f, 3.0f, 0.0f}}, 90u);
        {
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Dynamic;
            Collider col{};
            col.shape = ColliderShapeType::Sphere;
            col.half_extents = {0.5f, 0.0f, 0.0f};
            phys_eng->add_rigid_body(falling, rb, col);
        }

        CHECK(phys_eng->start_sim_worker(120.0), "start_sim_worker(120 Hz) succeeded");

        bool dropped_below_start = false;
        bool worker_batches_valid = true;
        uint64_t worker_last_frame = 0u;
        const auto phys_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < phys_deadline) {
            MetaPoseEvent pose{};
            pose.pose_slot = META_POSE_HEAD;
            pose.qw = 1.0f;
            pose.flags = META_POSE_TRACKED;
            (void)meta_engine_push_poses(phys_handle, &pose, 1u, sizeof(MetaPoseEvent));

            MetaFrameSnapshot psnap{};
            if (meta_engine_swap_and_poll(phys_handle, &psnap) == META_OK) {
                if (psnap.frame_index < worker_last_frame) {
                    worker_batches_valid = false;
                }
                worker_last_frame = psnap.frame_index;

                uint32_t sum = 0u;
                for (uint32_t bi = 0u; bi < psnap.batch_count; ++bi) {
                    sum += psnap.batches[bi].transform_count;
                }
                if (sum != psnap.transform_count) {
                    worker_batches_valid = false;
                }

                if (const MetaRenderTransform* t = find_by_asset(psnap, 90u);
                    t != nullptr && t->py < 2.5f) {
                    dropped_below_start = true;
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        phys_eng->stop_sim_worker();
        CHECK(!phys_eng->is_sim_worker_running(), "stop_sim_worker joined cleanly");
        CHECK(worker_batches_valid && dropped_below_start,
              "concurrent worker physics stepped & polled safely (frames=%llu)",
              static_cast<unsigned long long>(worker_last_frame));

        meta_engine_destroy(phys_handle);
    }

    std::printf("== 11. Sleeping bodies wake on support removal/move and gravity change ==\n");
    {
        auto run = [](int mode) -> float {
            const MetaEngineConfig cfg = make_config();
            void* handle = meta_engine_create(&cfg);
            auto* eng = static_cast<MetaEngine*>(handle);
            const entt::entity floor = spawn_floor(*eng, 1u);
            const entt::entity box = eng->create_entity(TRS{Vec3{0.0f, 0.5f, 0.0f}}, 2u);
            eng->add_rigid_body(box, RigidBody{}, Collider{});
            for (int i = 0; i < 180; ++i) {
                meta_engine_step(handle, 1.0f / 60.0f);
            }
            CHECK(eng->physics_stats().active_body_count == 0u, "box fell asleep on the floor");
            if (mode == 0) {
                eng->destroy_entity(floor);
            } else if (mode == 1) {
                eng->teleport_body(floor, TRS{Vec3{500.0f, -0.5f, 0.0f}});
            } else {
                eng->set_gravity(Vec3{0.0f, 9.81f, 0.0f});
            }
            for (int i = 0; i < 60; ++i) {
                meta_engine_step(handle, 1.0f / 60.0f);
            }
            const float y = eng->registry().get<meta::WorldTransform>(box).trs.position.y;
            meta_engine_destroy(handle);
            return y;
        };
        const float destroyed_y = run(0);
        CHECK(destroyed_y < -1.0f, "box falls after its floor is destroyed (y=%.3f)",
              static_cast<double>(destroyed_y));
        const float moved_y = run(1);
        CHECK(moved_y < -1.0f, "box falls after its floor is teleported away (y=%.3f)",
              static_cast<double>(moved_y));
        const float gravity_y = run(2);
        CHECK(gravity_y > 1.5f, "sleeping box reacts to a gravity change (y=%.3f)",
              static_cast<double>(gravity_y));
    }

    std::printf("== 12. Dynamic body parented to another dynamic body stays on its Jolt pose ==\n");
    for (int order = 0; order < 2; ++order) {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});

        const entt::entity parent = eng->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 40u);
        const entt::entity child = eng->create_entity(TRS{Vec3{0.0f, 5.0f, 0.0f}}, 41u);
        eng->attach(parent, child);
        RigidBody moving{};
        moving.linear_damping = 0.0f;
        moving.linear_velocity = {60.0f, 0.0f, 0.0f};
        RigidBody still{};
        if (order == 0) {
            eng->add_rigid_body(parent, moving, Collider{});
            eng->add_rigid_body(child, still, Collider{});
        } else {
            eng->add_rigid_body(child, still, Collider{});
            eng->add_rigid_body(parent, moving, Collider{});
        }

        MetaFrameSnapshot snap{};
        float max_drift = 0.0f;
        for (int i = 0; i < 12; ++i) {
            meta_engine_step(handle, 1.0f / 120.0f);
            meta_engine_swap_and_poll(handle, &snap);
            max_drift = std::max(max_drift, std::fabs(find_by_asset(snap, 41u)->px));
        }
        CHECK(max_drift < 1e-3f, "resting child body not dragged by parent body (order=%d, drift=%.4f)",
              order, static_cast<double>(max_drift));
        meta_engine_destroy(handle);
    }

    std::printf("== 13. Teleporting a parent carries the bodies of its whole subtree ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});

        const entt::entity root = eng->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 50u);
        const entt::entity child = eng->create_entity(TRS{Vec3{0.0f, 5.0f, 0.0f}}, 51u);
        eng->attach(root, child);
        eng->add_rigid_body(child, RigidBody{}, Collider{});
        meta_engine_step(handle, 1.0f / 60.0f);

        eng->teleport_body(root, TRS{Vec3{100.0f, 0.0f, 0.0f}});
        for (int i = 0; i < 3; ++i) {
            meta_engine_step(handle, 1.0f / 60.0f);
        }
        const Vec3 p = eng->registry().get<meta::WorldTransform>(child).trs.position;
        CHECK(near(p.x, 100.0f) && near(p.y, 5.0f), "child body moved with teleported root (%.2f, %.2f)",
              static_cast<double>(p.x), static_cast<double>(p.y));
        meta_engine_destroy(handle);
    }

    std::printf("== 14. Static collider follows its moving parent ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);

        const entt::entity level = eng->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 60u);
        const entt::entity floor = spawn_floor(*eng, 61u);
        eng->attach(level, floor);
        meta_engine_step(handle, 1.0f / 60.0f);

        // Raise the whole level by 10 m; a ball dropped above must land on it.
        eng->set_local_transform(level, TRS{Vec3{0.0f, 10.0f, 0.0f}});
        const entt::entity ball = eng->create_entity(TRS{Vec3{0.0f, 13.0f, 0.0f}}, 62u);
        eng->add_rigid_body(ball, RigidBody{}, Collider{});
        for (int i = 0; i < 180; ++i) {
            meta_engine_step(handle, 1.0f / 60.0f);
        }
        const float y = eng->registry().get<meta::WorldTransform>(ball).trs.position.y;
        CHECK(near(y, 10.5f, 0.05f), "ball landed on the raised floor (y=%.3f)",
              static_cast<double>(y));
        meta_engine_destroy(handle);
    }

    std::printf("== 15. set_local_transform on a dynamic body teleports without a streak ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        const entt::entity e = eng->create_entity(TRS{}, 70u);
        eng->add_rigid_body(e, RigidBody{}, Collider{});
        MetaFrameSnapshot snap{};
        for (int i = 0; i < 4; ++i) {
            meta_engine_step(handle, 1.0f / 120.0f);
        }
        eng->set_local_transform(e, TRS{Vec3{100.0f, 0.0f, 0.0f}});
        bool exact = true;
        for (int i = 0; i < 4; ++i) {
            meta_engine_step(handle, 1.0f / 120.0f);
            meta_engine_swap_and_poll(handle, &snap);
            exact = exact && near(find_by_asset(snap, 70u)->px, 100.0f);
        }
        CHECK(exact, "teleported body never rendered between old and new pose");
        meta_engine_destroy(handle);
    }

    std::printf("== 16. Per-frame driven kinematic body is smooth on high-Hz hosts ==\n");
    for (const double hz : {120.0, 144.0, 240.0}) {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        const entt::entity e = eng->create_entity(TRS{}, 80u);
        RigidBody rb{};
        rb.motion_type = BodyMotionType::Kinematic;
        eng->add_rigid_body(e, rb, Collider{});

        const float dt = static_cast<float>(1.0 / hz);
        const float speed = 60.0f;
        float x = 0.0f;
        float prev_px = 0.0f;
        float max_err = 0.0f;
        MetaFrameSnapshot snap{};
        for (int i = 0; i < 64; ++i) {
            x += speed * dt;
            eng->set_local_transform(e, TRS{Vec3{x, 0.0f, 0.0f}});
            meta_engine_step(handle, dt);
            meta_engine_swap_and_poll(handle, &snap);
            const float px = find_by_asset(snap, 80u)->px;
            if (i >= 16) {
                max_err = std::max(max_err, std::fabs((px - prev_px) - speed * dt));
            }
            prev_px = px;
        }
        CHECK(max_err < 1e-2f, "%.0f Hz kinematic motion is uniform (max_err=%.4f m)", hz,
              static_cast<double>(max_err));
        meta_engine_destroy(handle);
    }

    std::printf("== 17. Children of bodies stay rigid and keep per-frame animation smooth ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        const entt::entity spinner = eng->create_entity(TRS{}, 90u);
        const entt::entity arm = eng->create_entity(TRS{Vec3{3.0f, 0.0f, 0.0f}}, 91u);
        eng->attach(spinner, arm);
        RigidBody rb{};
        rb.angular_damping = 0.0f;
        rb.angular_velocity = {0.0f, 20.0f, 0.0f};
        eng->add_rigid_body(spinner, rb, Collider{});

        MetaFrameSnapshot snap{};
        float radius_err = 0.0f;
        for (int i = 0; i < 24; ++i) {
            meta_engine_step(handle, 1.0f / 120.0f);
            meta_engine_swap_and_poll(handle, &snap);
            const MetaRenderTransform* a = find_by_asset(snap, 91u);
            radius_err = std::max(radius_err, std::fabs(std::hypot(a->px, a->pz) - 3.0f));
        }
        CHECK(radius_err < 1e-3f, "child keeps its radius on a spinning body (err=%.4f m)",
              static_cast<double>(radius_err));

        // Animate the child per frame while the parent translates.
        const entt::entity cart = eng->create_entity(TRS{Vec3{0.0f, 20.0f, 0.0f}}, 92u);
        const entt::entity part = eng->create_entity(TRS{}, 93u);
        eng->attach(cart, part);
        RigidBody moving{};
        moving.linear_damping = 0.0f;
        moving.linear_velocity = {60.0f, 0.0f, 0.0f};
        eng->add_rigid_body(cart, moving, Collider{});
        float local_x = 0.0f;
        float prev_rel = 0.0f;
        float max_err = 0.0f;
        for (int i = 0; i < 32; ++i) {
            local_x += 0.1f;
            eng->set_local_transform(part, TRS{Vec3{local_x, 0.0f, 0.0f}});
            meta_engine_step(handle, 1.0f / 120.0f);
            meta_engine_swap_and_poll(handle, &snap);
            const float rel = find_by_asset(snap, 93u)->px - find_by_asset(snap, 92u)->px;
            if (i >= 8) {
                max_err = std::max(max_err, std::fabs((rel - prev_rel) - 0.1f));
            }
            prev_rel = rel;
        }
        CHECK(max_err < 1e-3f, "animated child of a moving body is uniform (max_err=%.4f m)",
              static_cast<double>(max_err));
        meta_engine_destroy(handle);
    }

    std::printf("== 18. Non-finite physics inputs are rejected ==\n");
    {
        const MetaEngineConfig cfg = make_config();
        void* handle = meta_engine_create(&cfg);
        auto* eng = static_cast<MetaEngine*>(handle);
        const entt::entity e = eng->create_entity(TRS{}, 95u);
        eng->add_rigid_body(e, RigidBody{}, Collider{});
        meta_engine_step(handle, 1.0f / 60.0f);
        const float nan = std::nanf("");
        eng->set_gravity(Vec3{0.0f, nan, 0.0f});
        eng->apply_impulse(e, Vec3{nan, 0.0f, 0.0f});
        eng->apply_force(e, Vec3{nan, 0.0f, 0.0f});
        eng->set_linear_velocity(e, Vec3{nan, 0.0f, 0.0f});
        eng->teleport_body(e, TRS{Vec3{nan, 0.0f, 0.0f}});
        for (int i = 0; i < 10; ++i) {
            meta_engine_step(handle, 1.0f / 60.0f);
        }
        const Vec3 p = eng->registry().get<meta::WorldTransform>(e).trs.position;
        CHECK(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
                  std::isfinite(eng->gravity().y),
              "body and gravity stay finite (y=%.3f)", static_cast<double>(p.y));
        meta_engine_destroy(handle);
    }

    std::printf("== 19. Scene loader: scaled default colliders & stray physics tokens ==\n");
    {
        const auto dir = std::filesystem::temp_directory_path() / "meta_engine_phase2_scale";
        std::filesystem::create_directories(dir);
        const std::string root = dir.string();
        {
            std::ofstream f(dir / "meta_scene.txt");
            f << "asset 1 m\n"
              << "entity Group pos 0 0 0 scale 4 asset 1\n"
              << "entity Slab parent Group pos 0 0 0 asset 1 body static\n"
              << "entity Ball pos 0 6 0 asset 1 body dynamic collider sphere 0.5\n";
        }
        {
            const MetaEngineConfig cfg = make_config(root.c_str());
            void* handle = meta_engine_create(&cfg);
            for (int i = 0; i < 180; ++i) {
                meta_engine_step(handle, 1.0f / 60.0f);
            }
            MetaFrameSnapshot snap{};
            meta_engine_swap_and_poll(handle, &snap);
            float ball_y = -99.0f;
            for (uint32_t i = 0; i < snap.transform_count; ++i) {
                if (snap.transforms[i].sx < 2.0f) {
                    ball_y = snap.transforms[i].py;
                }
            }
            // Slab inherits scale 4 -> box half-height 2 -> ball rests at y = 2.5.
            CHECK(near(ball_y, 2.5f, 0.05f), "default collider uses world scale (ball y=%.3f)",
                  static_cast<double>(ball_y));
            meta_engine_destroy(handle);
        }
        {
            std::ofstream f(dir / "meta_scene.txt");
            f << "asset 1 m\nentity A asset 1 friction 0.5\n";
        }
        {
            const MetaEngineConfig cfg = make_config(root.c_str());
            void* handle = meta_engine_create(&cfg);
            meta_engine_step(handle, 1.0f / 60.0f);
            MetaFrameSnapshot snap{};
            meta_engine_swap_and_poll(handle, &snap);
            CHECK(snap.transform_count == 0u, "friction without body/collider rejects the scene");
            meta_engine_destroy(handle);
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::printf("\n%s: %d failure(s)\n", g_failures == 0 ? "ALL PHASE 2 TESTS PASSED" : "PHASE 2 TESTS FAILED",
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
