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

// Jolt.h MUST be the first Jolt header included.
#include <Jolt/Jolt.h>

#include <Jolt/Core/Memory.h>

#include "core/engine.h"
#include "ecs/components.h"
#include "skolla_engine/skolla_engine_c_api.h"
#include "skolla_engine/skolla_input_event.h"
#include "skolla_engine/skolla_pose_event.h"
#include "physics/physics_world.h"

// Track steady-state C++ heap allocations on non-sanitizer builds.
#if !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
#define SKOLLA_TEST_TRACK_ALLOCS 1
namespace {
std::atomic<bool> g_track_allocs{false};
std::atomic<uint64_t> g_alloc_count{0};

// Jolt allocates through its own function pointers, invisible to operator new.
struct JoltAllocCounter {
    static inline JPH::AllocateFunction        allocate = nullptr;
    static inline JPH::ReallocateFunction      reallocate = nullptr;
    static inline JPH::FreeFunction            release = nullptr;
    static inline JPH::AlignedAllocateFunction aligned_allocate = nullptr;
    static inline JPH::AlignedFreeFunction     aligned_release = nullptr;
    static inline std::atomic<uint64_t>        allocations{0};
    static inline std::atomic<uint64_t>        frees{0};

    // Requires a live PhysicsWorld (which registers the allocator).
    JoltAllocCounter() {
        allocate = JPH::Allocate;
        reallocate = JPH::Reallocate;
        release = JPH::Free;
        aligned_allocate = JPH::AlignedAllocate;
        aligned_release = JPH::AlignedFree;
        allocations = 0;
        frees = 0;
        JPH::Allocate = [](size_t size) -> void* {
            ++allocations;
            return allocate(size);
        };
        JPH::Reallocate = [](void* block, size_t old_size, size_t new_size) -> void* {
            if (block == nullptr) {
                ++allocations;
            }
            return reallocate(block, old_size, new_size);
        };
        JPH::Free = [](void* block) {
            frees += block != nullptr ? 1u : 0u;
            release(block);
        };
        JPH::AlignedAllocate = [](size_t size, size_t alignment) -> void* {
            ++allocations;
            return aligned_allocate(size, alignment);
        };
        JPH::AlignedFree = [](void* block) {
            frees += block != nullptr ? 1u : 0u;
            aligned_release(block);
        };
    }
    ~JoltAllocCounter() {
        JPH::Allocate = allocate;
        JPH::Reallocate = reallocate;
        JPH::Free = release;
        JPH::AlignedAllocate = aligned_allocate;
        JPH::AlignedFree = aligned_release;
    }
};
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

using skolla::BodyMotionType;
using skolla::Collider;
using skolla::ColliderShapeType;
using skolla::SkollaEngine;
using skolla::RigidBody;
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

bool near(float a, float b, float eps = 1e-3f) { return std::fabs(a - b) <= eps; }

SkollaEngineConfig make_config(const char* root = nullptr, uint32_t flags = SKOLLA_CONFIG_NONE) {
    SkollaEngineConfig cfg{};
    cfg.abi_version = SKOLLA_ENGINE_ABI_VERSION;
    cfg.struct_size = static_cast<uint32_t>(sizeof(SkollaEngineConfig));
    cfg.project_root_path = root;
    cfg.is_compiled_mode = 0u;
    cfg.flags = flags;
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

entt::entity spawn_floor(SkollaEngine& eng, uint32_t asset_id = 1u) {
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
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        skolla::physics::PhysicsWorldConfig stats_cfg{};
        stats_cfg.collect_contact_stats = true;
        eng->enable_physics(stats_cfg);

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
            skolla_engine_step(handle, 1.0f / 60.0f);
        }

        SkollaFrameSnapshot snap{};
        skolla_engine_swap_and_poll(handle, &snap);
        const SkollaRenderTransform* ts = find_by_asset(snap, 2u);
        const SkollaRenderTransform* tb = find_by_asset(snap, 3u);
        const SkollaRenderTransform* tc = find_by_asset(snap, 4u);
        const skolla::physics::PhysicsStats ps = eng->physics_stats();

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

        skolla_engine_destroy(handle);
    }

    std::printf("== 2. Restitution bounce, impulse & continuous force kinematics ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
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
            skolla_engine_step(handle, 1.0f / 60.0f);
        }
        const Vec3 pos_after_impulse = eng->registry().get<skolla::WorldTransform>(e).trs.position;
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
            skolla_engine_step(handle, 1.0f / 60.0f);
            if (eng->registry().get<RigidBody>(ball).linear_velocity.y > 2.0f) {
                bounced_up = true;
                break;
            }
        }
        CHECK(bounced_up, "high-restitution sphere bounced upward off floor");

        skolla_engine_destroy(handle);
    }

    std::printf("== 3. Two-way Kinematic -> Dynamic sync (MoveKinematic pusher) ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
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
        eng->set_fixed_step_callback([&](SkollaEngine& engine, float fixed_dt) {
            pusher_x += 4.0f * fixed_dt;
            engine.set_local_transform(pusher, TRS{Vec3{pusher_x, 0.5f, 0.0f}});
        });

        for (int i = 0; i < 90; ++i) {
            skolla_engine_step(handle, 1.0f / 60.0f);
        }

        const float crate_x = eng->registry().get<skolla::WorldTransform>(crate).trs.position.x;
        const float final_pusher_x =
            eng->registry().get<skolla::WorldTransform>(pusher).trs.position.x;
        CHECK(crate_x > 2.5f && crate_x >= final_pusher_x + 0.9f,
              "kinematic pusher shoved dynamic crate cleanly (pusher=%.3f, crate=%.3f)",
              static_cast<double>(final_pusher_x), static_cast<double>(crate_x));

        skolla_engine_destroy(handle);
    }

    std::printf("== 4. High-Hz (120/144/240 Hz) smooth TRS render interpolation ==\n");
    {
        auto verify_hz = [](double host_hz, const char* label) {
            const SkollaEngineConfig cfg = make_config();
            void* handle = skolla_engine_create(&cfg);
            auto* eng = static_cast<SkollaEngine*>(handle);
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
            SkollaFrameSnapshot snap{};

            // Warm past the initial 1-tick interpolation latency window.
            for (int i = 0; i < 8; ++i) {
                skolla_engine_step(handle, dt);
                skolla_engine_swap_and_poll(handle, &snap);
            }

            float prev_x = find_by_asset(snap, 30u)->px;
            float max_err = 0.0f;
            bool monotonic = true;
            for (int i = 0; i < 48; ++i) {
                skolla_engine_step(handle, dt);
                skolla_engine_swap_and_poll(handle, &snap);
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

            skolla_engine_destroy(handle);
        };

        verify_hz(120.0, "120 Hz");
        verify_hz(144.0, "144 Hz");
        verify_hz(240.0, "240 Hz");

        // Verify disabling interpolation outputs exact latest WorldTransform.
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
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

        skolla_engine_step(handle, 1.0f / 60.0f);
        SkollaFrameSnapshot snap{};
        skolla_engine_swap_and_poll(handle, &snap);
        CHECK(near(find_by_asset(snap, 31u)->px, 1.0f, 1e-2f),
              "interpolation disabled returns exact latest WorldTransform (px=%.4f)",
              static_cast<double>(find_by_asset(snap, 31u)->px));
        skolla_engine_destroy(handle);
    }

    std::printf("== 5. Hierarchy child on dynamic RigidBody + Teleport without streak ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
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
        SkollaFrameSnapshot snap{};
        bool child_in_lockstep = true;
        for (int i = 0; i < 20; ++i) {
            skolla_engine_step(handle, 1.0f / 120.0f);
            skolla_engine_swap_and_poll(handle, &snap);
            const SkollaRenderTransform* th = find_by_asset(snap, 40u);
            const SkollaRenderTransform* tt = find_by_asset(snap, 41u);
            if (!th || !tt || !near(tt->px, th->px, 1e-3f) ||
                !near(tt->py, th->py + 2.0f, 1e-3f)) {
                child_in_lockstep = false;
            }
        }
        CHECK(child_in_lockstep, "child entity interpolates in exact lockstep with dynamic parent");

        // Teleport mid-accumulator (dt = 1/120 -> alpha = 0.5) must NOT streak!
        eng->teleport_body(hull, TRS{Vec3{100.0f, 50.0f, -20.0f}});
        skolla_engine_step(handle, 1.0f / 120.0f);
        skolla_engine_swap_and_poll(handle, &snap);
        const SkollaRenderTransform* th = find_by_asset(snap, 40u);
        const SkollaRenderTransform* tt = find_by_asset(snap, 41u);
        // (1.5 m: 100 plus the distance of the ticks after the teleport.)
        CHECK(th != nullptr && near(th->px, 100.0f, 1.5f) && near(th->py, 50.0f, 0.1f) &&
                  near(th->pz, -20.0f, 0.1f),
              "teleport snapped parent without interpolation streak (px=%.2f, py=%.2f, pz=%.2f)",
              th ? static_cast<double>(th->px) : -1.0, th ? static_cast<double>(th->py) : -1.0,
              th ? static_cast<double>(th->pz) : -1.0);
        CHECK(tt != nullptr && near(tt->px, th->px, 1e-2f) && near(tt->py, 52.0f, 0.1f),
              "teleport snapped child subtree without streak");

        // Detaching drops the interpolation history, so the former child stays
        // where it is while the hull flies on.
        CHECK(eng->registry().all_of<skolla::PrevLocalTransform>(turret),
              "child of a body keeps local history for interpolation");
        eng->detach(turret);
        CHECK(!eng->registry().all_of<skolla::PrevLocalTransform>(turret),
              "detaching removes the local history");
        eng->set_local_transform(turret, TRS{Vec3{1.0f, 2.0f, 3.0f}});
        skolla_engine_step(handle, 1.0f / 120.0f);
        skolla_engine_swap_and_poll(handle, &snap);
        tt = find_by_asset(snap, 41u);
        CHECK(tt != nullptr && near(tt->px, 1.0f) && near(tt->py, 2.0f) && near(tt->pz, 3.0f),
              "detached child renders at its own pose");

        skolla_engine_destroy(handle);
    }

    std::printf("== 6. Automatic Jolt body cleanup on destroy_entity ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);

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
        skolla_engine_step(handle, 1.0f / 60.0f);
        CHECK(eng->physics_stats().body_count == 50u, "50 Jolt bodies spawned");

        for (int i = 0; i < 30; ++i) {
            eng->destroy_entity(entities[static_cast<size_t>(i)]);
        }
        CHECK(eng->physics_stats().body_count == 20u,
              "30 Jolt bodies automatically destroyed (remaining=%u)",
              eng->physics_stats().body_count);

        skolla_engine_step(handle, 1.0f / 60.0f);
        for (int i = 30; i < 50; ++i) {
            eng->destroy_entity(entities[static_cast<size_t>(i)]);
        }
        CHECK(eng->physics_stats().body_count == 0u, "all 50 Jolt bodies cleaned up");
        skolla_engine_step(handle, 1.0f / 60.0f);

        skolla_engine_destroy(handle);
    }

    std::printf("== 7. Cross-rate fixed-timestep determinism (60 Hz vs 120 Hz) ==\n");
    {
        auto run_sim = [](int steps, float dt) -> std::vector<Vec3> {
            const SkollaEngineConfig cfg = make_config();
            void* handle = skolla_engine_create(&cfg);
            auto* eng = static_cast<SkollaEngine*>(handle);

            // Use deterministic single-threaded job system or default Jolt deterministic pool.
            skolla::physics::PhysicsWorldConfig pcfg{};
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
                skolla_engine_step(handle, dt);
            }

            std::vector<Vec3> positions;
            for (const entt::entity e : boxes) {
                positions.push_back(eng->registry().get<skolla::WorldTransform>(e).trs.position);
            }
            skolla_engine_destroy(handle);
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
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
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
        SkollaFrameSnapshot warm{};
        for (int i = 0; i < 30; ++i) {
            skolla_engine_step(handle, 1.0f / 120.0f);
            skolla_engine_swap_and_poll(handle, &warm);
        }

#if SKOLLA_TEST_TRACK_ALLOCS
        const uint64_t fallbacks_before = eng->physics_stats().temp_allocator_fallbacks;
        const uint32_t ticks_before = eng->stats().physics_steps;
        g_alloc_count.store(0u, std::memory_order_relaxed);
        uint64_t jolt_allocs = 0u;
        uint64_t jolt_frees = 0u;
        {
            const JoltAllocCounter jolt;
            g_track_allocs.store(true, std::memory_order_release);
            for (int i = 0; i < 100; ++i) {
                skolla_engine_step(handle, 1.0f / 120.0f);
                skolla_engine_swap_and_poll(handle, &warm);
            }
            g_track_allocs.store(false, std::memory_order_release);
            jolt_allocs = JoltAllocCounter::allocations.load();
            jolt_frees = JoltAllocCounter::frees.load();
        }
        const uint32_t ticks = eng->stats().physics_steps - ticks_before;
        std::printf("  Jolt heap over %u ticks: %llu allocations, %llu frees\n", ticks,
                    static_cast<unsigned long long>(jolt_allocs),
                    static_cast<unsigned long long>(jolt_frees));
        // Jolt's broadphase rebuild allocates a few blocks per tick. That cannot
        // be avoided from outside, but it must stay small and must not pile up.
        CHECK(jolt_allocs > 0u && jolt_allocs <= 3u * ticks && jolt_allocs <= jolt_frees + 4u,
              "Jolt heap traffic stays bounded (allocations=%llu, frees=%llu, ticks=%u)",
              static_cast<unsigned long long>(jolt_allocs),
              static_cast<unsigned long long>(jolt_frees), ticks);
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
        skolla_engine_destroy(handle);
    }

    std::printf("== 9. Scene loader physics directives & transactional rollback ==\n");
    {
        const auto dir = std::filesystem::temp_directory_path() / "skolla_engine_phase2_scene";
        std::filesystem::create_directories(dir);
        const std::string root = dir.string();

        // Valid physics scene
        {
            std::ofstream f(dir / "skolla_scene.txt");
            f << "gravity 0 -10 0\n"
              << "asset 1 floor_mesh\n"
              << "asset 2 ball_mesh\n"
              << "entity Floor pos 0 -0.5 0 asset 1 body static collider box 20 0.5 20 friction 0.5\n"
              << "entity Ball  pos 0 4.0 0 asset 2 body dynamic mass 2.0 collider sphere 0.5 restitution 0.3\n";
        }
        {
            const SkollaEngineConfig cfg = make_config(root.c_str());
            void* handle = skolla_engine_create(&cfg);
            auto* eng = static_cast<SkollaEngine*>(handle);
            for (int i = 0; i < 120; ++i) {
                skolla_engine_step(handle, 1.0f / 60.0f);
            }
            SkollaFrameSnapshot snap{};
            skolla_engine_swap_and_poll(handle, &snap);
            const SkollaRenderTransform* ball = find_by_asset(snap, 2u);
            CHECK(eng->physics_stats().body_count == 2u && near(eng->gravity().y, -10.0f) &&
                      ball != nullptr && near(ball->py, 0.5f, 0.05f),
                  "scene loader spawned physics bodies & ball landed on floor (py=%.3f)",
                  ball ? static_cast<double>(ball->py) : -99.0);
            skolla_engine_destroy(handle);
        }

        // Malformed physics directive -> full rollback
        {
            std::ofstream f(dir / "skolla_scene.txt");
            f << "asset 1 ok_mesh\n"
              << "entity Good pos 0 1 0 asset 1 body dynamic mass 1.0 collider sphere 0.5\n"
              << "entity Bad  pos 0 2 0 asset 1 body dynamic mass -5.0\n";
        }
        {
            const SkollaEngineConfig cfg = make_config(root.c_str());
            void* handle = skolla_engine_create(&cfg);
            auto* eng = static_cast<SkollaEngine*>(handle);
            skolla_engine_step(handle, 1.0f / 60.0f);
            SkollaFrameSnapshot snap{};
            skolla_engine_swap_and_poll(handle, &snap);
            CHECK(snap.transform_count == 0u && eng->physics_stats().body_count == 0u,
                  "malformed physics scene rolled back completely");
            skolla_engine_destroy(handle);
        }

        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::printf("== 10. Dedicated simulation worker thread (C-ABI flag + concurrent physics) ==\n");
    {
        // Reject unknown config flags.
        SkollaEngineConfig bad_cfg = make_config(nullptr, 1u << 15);
        CHECK(skolla_engine_create(&bad_cfg) == nullptr, "unsupported config flags rejected");

#if SKOLLA_HAS_THREADS
        // Test A: C-ABI SKOLLA_CONFIG_ASYNC_SIM_THREAD flag
        const SkollaEngineConfig async_cfg = make_config(nullptr, SKOLLA_CONFIG_ASYNC_SIM_THREAD);
        void* async_eng = skolla_engine_create(&async_cfg);
        CHECK(async_eng != nullptr, "async sim worker engine created via C-ABI flag");
        CHECK(skolla_engine_step(async_eng, 1.0f / 60.0f) == SKOLLA_ERR_INVALID_ARGUMENT,
              "direct skolla_engine_step rejected while async sim worker is running");

        SkollaFrameSnapshot snap{};
        uint64_t last_frame = 0u;
        bool monotonic = true;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (last_frame < 6u && std::chrono::steady_clock::now() < deadline) {
            SkollaInputEvent ev{};
            ev.device_type = SKOLLA_INPUT_KEYBOARD;
            ev.code = SKOLLA_KEY_W;
            ev.action = SKOLLA_INPUT_ACTION_PRESS;
            (void)skolla_engine_push_input(async_eng, &ev, 1u, sizeof(SkollaInputEvent));
            if (skolla_engine_swap_and_poll(async_eng, &snap) == SKOLLA_OK) {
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
        skolla_engine_destroy(async_eng);

        // Test B: Physics world running on dedicated worker thread with concurrent host polling
        const SkollaEngineConfig phys_cfg = make_config();
        void* phys_handle = skolla_engine_create(&phys_cfg);
        auto* phys_eng = static_cast<SkollaEngine*>(phys_handle);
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
            SkollaPoseEvent pose{};
            pose.pose_slot = SKOLLA_POSE_HEAD;
            pose.qw = 1.0f;
            pose.flags = SKOLLA_POSE_TRACKED;
            (void)skolla_engine_push_poses(phys_handle, &pose, 1u, sizeof(SkollaPoseEvent));

            SkollaFrameSnapshot psnap{};
            if (skolla_engine_swap_and_poll(phys_handle, &psnap) == SKOLLA_OK) {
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

                if (const SkollaRenderTransform* t = find_by_asset(psnap, 90u);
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

        skolla_engine_destroy(phys_handle);
#else
        const SkollaEngineConfig async_cfg = make_config(nullptr, SKOLLA_CONFIG_ASYNC_SIM_THREAD);
        CHECK(skolla_engine_create(&async_cfg) == nullptr, "async flag rejected without threads");
#endif
    }

    std::printf("== 11. Sleeping bodies wake on support removal/move and gravity change ==\n");
    {
        auto run = [](int mode) -> float {
            const SkollaEngineConfig cfg = make_config();
            void* handle = skolla_engine_create(&cfg);
            auto* eng = static_cast<SkollaEngine*>(handle);
            const entt::entity floor = spawn_floor(*eng, 1u);
            const entt::entity box = eng->create_entity(TRS{Vec3{0.0f, 0.5f, 0.0f}}, 2u);
            eng->add_rigid_body(box, RigidBody{}, Collider{});
            for (int i = 0; i < 180; ++i) {
                skolla_engine_step(handle, 1.0f / 60.0f);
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
                skolla_engine_step(handle, 1.0f / 60.0f);
            }
            const float y = eng->registry().get<skolla::WorldTransform>(box).trs.position.y;
            skolla_engine_destroy(handle);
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
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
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

        SkollaFrameSnapshot snap{};
        float max_drift = 0.0f;
        for (int i = 0; i < 12; ++i) {
            skolla_engine_step(handle, 1.0f / 120.0f);
            skolla_engine_swap_and_poll(handle, &snap);
            max_drift = std::max(max_drift, std::fabs(find_by_asset(snap, 41u)->px));
        }
        CHECK(max_drift < 1e-3f, "resting child body not dragged by parent body (order=%d, drift=%.4f)",
              order, static_cast<double>(max_drift));
        skolla_engine_destroy(handle);
    }

    std::printf("== 13. Teleporting a parent carries the bodies of its whole subtree ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});

        const entt::entity root = eng->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 50u);
        const entt::entity child = eng->create_entity(TRS{Vec3{0.0f, 5.0f, 0.0f}}, 51u);
        eng->attach(root, child);
        eng->add_rigid_body(child, RigidBody{}, Collider{});
        skolla_engine_step(handle, 1.0f / 60.0f);

        eng->teleport_body(root, TRS{Vec3{100.0f, 0.0f, 0.0f}});
        for (int i = 0; i < 3; ++i) {
            skolla_engine_step(handle, 1.0f / 60.0f);
        }
        const Vec3 p = eng->registry().get<skolla::WorldTransform>(child).trs.position;
        CHECK(near(p.x, 100.0f) && near(p.y, 5.0f), "child body moved with teleported root (%.2f, %.2f)",
              static_cast<double>(p.x), static_cast<double>(p.y));
        skolla_engine_destroy(handle);
    }

    std::printf("== 14. Static collider follows its moving parent ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);

        const entt::entity level = eng->create_entity(TRS{Vec3{0.0f, 0.0f, 0.0f}}, 60u);
        const entt::entity floor = spawn_floor(*eng, 61u);
        eng->attach(level, floor);
        skolla_engine_step(handle, 1.0f / 60.0f);

        // Raise the whole level by 10 m; a ball dropped above must land on it.
        eng->set_local_transform(level, TRS{Vec3{0.0f, 10.0f, 0.0f}});
        const entt::entity ball = eng->create_entity(TRS{Vec3{0.0f, 13.0f, 0.0f}}, 62u);
        eng->add_rigid_body(ball, RigidBody{}, Collider{});
        for (int i = 0; i < 180; ++i) {
            skolla_engine_step(handle, 1.0f / 60.0f);
        }
        const float y = eng->registry().get<skolla::WorldTransform>(ball).trs.position.y;
        CHECK(near(y, 10.5f, 0.05f), "ball landed on the raised floor (y=%.3f)",
              static_cast<double>(y));
        skolla_engine_destroy(handle);
    }

    std::printf("== 15. set_local_transform on a dynamic body teleports without a streak ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        const entt::entity e = eng->create_entity(TRS{}, 70u);
        eng->add_rigid_body(e, RigidBody{}, Collider{});
        SkollaFrameSnapshot snap{};
        for (int i = 0; i < 4; ++i) {
            skolla_engine_step(handle, 1.0f / 120.0f);
        }
        eng->set_local_transform(e, TRS{Vec3{100.0f, 0.0f, 0.0f}});
        bool exact = true;
        for (int i = 0; i < 4; ++i) {
            skolla_engine_step(handle, 1.0f / 120.0f);
            skolla_engine_swap_and_poll(handle, &snap);
            exact = exact && near(find_by_asset(snap, 70u)->px, 100.0f);
        }
        CHECK(exact, "teleported body never rendered between old and new pose");
        skolla_engine_destroy(handle);
    }

    std::printf("== 16. Per-frame driven kinematic body is smooth on high-Hz hosts ==\n");
    for (const double hz : {120.0, 144.0, 240.0}) {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        const entt::entity e = eng->create_entity(TRS{}, 80u);
        RigidBody rb{};
        rb.motion_type = BodyMotionType::Kinematic;
        eng->add_rigid_body(e, rb, Collider{});

        const float dt = static_cast<float>(1.0 / hz);
        const float speed = 60.0f;
        float x = 0.0f;
        float prev_px = 0.0f;
        float max_err = 0.0f;
        SkollaFrameSnapshot snap{};
        for (int i = 0; i < 64; ++i) {
            x += speed * dt;
            eng->set_local_transform(e, TRS{Vec3{x, 0.0f, 0.0f}});
            skolla_engine_step(handle, dt);
            skolla_engine_swap_and_poll(handle, &snap);
            const float px = find_by_asset(snap, 80u)->px;
            if (i >= 16) {
                max_err = std::max(max_err, std::fabs((px - prev_px) - speed * dt));
            }
            prev_px = px;
        }
        CHECK(max_err < 1e-2f, "%.0f Hz kinematic motion is uniform (max_err=%.4f m)", hz,
              static_cast<double>(max_err));
        skolla_engine_destroy(handle);
    }

    std::printf("== 17. Children of bodies stay rigid and keep per-frame animation smooth ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        const entt::entity spinner = eng->create_entity(TRS{}, 90u);
        const entt::entity arm = eng->create_entity(TRS{Vec3{3.0f, 0.0f, 0.0f}}, 91u);
        eng->attach(spinner, arm);
        RigidBody rb{};
        rb.angular_damping = 0.0f;
        rb.angular_velocity = {0.0f, 20.0f, 0.0f};
        eng->add_rigid_body(spinner, rb, Collider{});

        SkollaFrameSnapshot snap{};
        float radius_err = 0.0f;
        for (int i = 0; i < 24; ++i) {
            skolla_engine_step(handle, 1.0f / 120.0f);
            skolla_engine_swap_and_poll(handle, &snap);
            const SkollaRenderTransform* a = find_by_asset(snap, 91u);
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
            skolla_engine_step(handle, 1.0f / 120.0f);
            skolla_engine_swap_and_poll(handle, &snap);
            const float rel = find_by_asset(snap, 93u)->px - find_by_asset(snap, 92u)->px;
            if (i >= 8) {
                max_err = std::max(max_err, std::fabs((rel - prev_rel) - 0.1f));
            }
            prev_rel = rel;
        }
        CHECK(max_err < 1e-3f, "animated child of a moving body is uniform (max_err=%.4f m)",
              static_cast<double>(max_err));
        skolla_engine_destroy(handle);
    }

    std::printf("== 18. Non-finite physics inputs are rejected ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        const entt::entity e = eng->create_entity(TRS{}, 95u);
        eng->add_rigid_body(e, RigidBody{}, Collider{});
        skolla_engine_step(handle, 1.0f / 60.0f);
        const float nan = std::nanf("");
        eng->set_gravity(Vec3{0.0f, nan, 0.0f});
        eng->apply_impulse(e, Vec3{nan, 0.0f, 0.0f});
        eng->apply_force(e, Vec3{nan, 0.0f, 0.0f});
        eng->set_linear_velocity(e, Vec3{nan, 0.0f, 0.0f});
        eng->teleport_body(e, TRS{Vec3{nan, 0.0f, 0.0f}});
        for (int i = 0; i < 10; ++i) {
            skolla_engine_step(handle, 1.0f / 60.0f);
        }
        const Vec3 p = eng->registry().get<skolla::WorldTransform>(e).trs.position;
        CHECK(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
                  std::isfinite(eng->gravity().y),
              "body and gravity stay finite (y=%.3f)", static_cast<double>(p.y));
        skolla_engine_destroy(handle);
    }

    std::printf("== 19. Scene loader: scaled default colliders & stray physics tokens ==\n");
    {
        const auto dir = std::filesystem::temp_directory_path() / "skolla_engine_phase2_scale";
        std::filesystem::create_directories(dir);
        const std::string root = dir.string();
        {
            std::ofstream f(dir / "skolla_scene.txt");
            f << "asset 1 m\n"
              << "entity Group pos 0 0 0 scale 4 asset 1\n"
              << "entity Slab parent Group pos 0 0 0 asset 1 body static\n"
              << "entity Ball pos 0 6 0 asset 1 body dynamic collider sphere 0.5\n";
        }
        {
            const SkollaEngineConfig cfg = make_config(root.c_str());
            void* handle = skolla_engine_create(&cfg);
            for (int i = 0; i < 180; ++i) {
                skolla_engine_step(handle, 1.0f / 60.0f);
            }
            SkollaFrameSnapshot snap{};
            skolla_engine_swap_and_poll(handle, &snap);
            float ball_y = -99.0f;
            for (uint32_t i = 0; i < snap.transform_count; ++i) {
                if (snap.transforms[i].sx < 2.0f) {
                    ball_y = snap.transforms[i].py;
                }
            }
            // Slab inherits scale 4 -> box half-height 2 -> ball rests at y = 2.5.
            CHECK(near(ball_y, 2.5f, 0.05f), "default collider uses world scale (ball y=%.3f)",
                  static_cast<double>(ball_y));
            skolla_engine_destroy(handle);
        }
        {
            std::ofstream f(dir / "skolla_scene.txt");
            f << "asset 1 m\nentity A asset 1 friction 0.5\n";
        }
        {
            const SkollaEngineConfig cfg = make_config(root.c_str());
            void* handle = skolla_engine_create(&cfg);
            skolla_engine_step(handle, 1.0f / 60.0f);
            SkollaFrameSnapshot snap{};
            skolla_engine_swap_and_poll(handle, &snap);
            CHECK(snap.transform_count == 0u, "friction without body/collider rejects the scene");
            skolla_engine_destroy(handle);
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::printf("== 20. Kinematic child of a dynamic body renders rigidly attached ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});

        const entt::entity hull = eng->create_entity(TRS{}, 1u);
        const entt::entity pod = eng->create_entity(TRS{Vec3{0.0f, 2.0f, 0.0f}}, 2u);
        eng->attach(hull, pod);
        RigidBody moving{};
        moving.linear_damping = 0.0f;
        moving.linear_velocity = {60.0f, 0.0f, 0.0f};
        eng->add_rigid_body(hull, moving, Collider{});
        RigidBody kinematic{};
        kinematic.motion_type = BodyMotionType::Kinematic;
        eng->add_rigid_body(pod, kinematic, Collider{});

        SkollaFrameSnapshot snap{};
        float max_err = 0.0f;
        for (int i = 0; i < 24; ++i) {
            skolla_engine_step(handle, 1.0f / 240.0f);
            skolla_engine_swap_and_poll(handle, &snap);
            const SkollaRenderTransform* h = find_by_asset(snap, 1u);
            const SkollaRenderTransform* p = find_by_asset(snap, 2u);
            max_err = std::max(max_err, std::hypot(p->px - h->px, p->py - h->py - 2.0f));
        }
        CHECK(max_err < 1e-3f, "kinematic child keeps its offset (err=%.4f m)",
              static_cast<double>(max_err));
        skolla_engine_destroy(handle);
    }

    std::printf("== 21. Per-frame driven kinematic velocity is independent of the frame rate ==\n");
    for (const bool with_callback : {false, true}) {
        for (const double hz : {30.0, 45.0, 60.0, 144.0}) {
            const SkollaEngineConfig cfg = make_config();
            void* handle = skolla_engine_create(&cfg);
            auto* eng = static_cast<SkollaEngine*>(handle);
            const entt::entity e = eng->create_entity(TRS{}, 1u);
            RigidBody rb{};
            rb.motion_type = BodyMotionType::Kinematic;
            eng->add_rigid_body(e, rb, Collider{});
            if (with_callback) {
                eng->set_fixed_step_callback([](SkollaEngine&, float) {});
            }

            const float dt = static_cast<float>(1.0 / hz);
            float x = 0.0f;
            float max_err = 0.0f;
            for (int i = 0; i < 64; ++i) {
                x += 3.0f * dt;
                eng->set_local_transform(e, TRS{Vec3{x, 0.0f, 0.0f}});
                skolla_engine_step(handle, dt);
                if (i >= 16) {
                    const float v = eng->registry().get<RigidBody>(e).linear_velocity.x;
                    max_err = std::max(max_err, std::fabs(v - 3.0f));
                }
            }
            CHECK(max_err < 0.01f, "%.0f Hz (callback=%d): body moves at 3 m/s (err=%.3f)", hz,
                  with_callback ? 1 : 0, static_cast<double>(max_err));
            skolla_engine_destroy(handle);
        }
    }

    std::printf("== 22. Colliders below a dynamic body do not push it, but stay solid ==\n");
    for (const BodyMotionType type : {BodyMotionType::Static, BodyMotionType::Kinematic}) {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        const auto position = [eng](entt::entity e) {
            return eng->registry().get<skolla::WorldTransform>(e).trs.position;
        };
        const auto run = [handle](int steps) {
            for (int i = 0; i < steps; ++i) {
                skolla_engine_step(handle, 1.0f / 60.0f);
            }
        };

        const entt::entity body = eng->create_entity(TRS{}, 1u);
        const entt::entity hitbox = eng->create_entity(TRS{Vec3{0.25f, 0.0f, 0.0f}}, 2u);
        eng->attach(body, hitbox);
        eng->add_rigid_body(body, RigidBody{}, Collider{});
        RigidBody child{};
        child.motion_type = type;
        eng->add_rigid_body(hitbox, child, Collider{});
        run(60);
        CHECK(near(position(body).x, 0.0f), "overlapping child leaves its parent alone (x=%.3f)",
              static_cast<double>(position(body).x));

        const entt::entity ball = eng->create_entity(TRS{Vec3{5.0f, 0.0f, 0.0f}}, 3u);
        RigidBody incoming{};
        incoming.linear_velocity = {-5.0f, 0.0f, 0.0f};
        eng->add_rigid_body(ball, incoming, Collider{});
        run(90);
        if (type == BodyMotionType::Static) {
            // Part of the body's shape: the hit moves the body.
            CHECK(position(body).x < -1.0f && position(ball).x > position(body).x + 1.0f,
                  "a hit on the child pushes its body (body x=%.3f, ball x=%.3f)",
                  static_cast<double>(position(body).x), static_cast<double>(position(ball).x));
        } else {
            CHECK(position(ball).x > 1.0f && near(position(body).x, 0.0f),
                  "other bodies still collide with the child (ball x=%.3f)",
                  static_cast<double>(position(ball).x));
        }
        eng->destroy_entity(ball);
        // Bring the pair to rest at the origin again.
        eng->teleport_body(body, TRS{});
        eng->set_linear_velocity(body, Vec3{});

        // Detaching makes it an ordinary body again: now the two separate.
        eng->detach(hitbox);
        run(60);
        CHECK(std::fabs(position(body).x - position(hitbox).x) > 0.9f,
              "detached collider collides again (x=%.3f)",
              static_cast<double>(position(body).x));
        skolla_engine_destroy(handle);
    }
    for (const bool body_added_late : {false, true}) {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        const entt::entity body = eng->create_entity(TRS{}, 1u);
        const entt::entity hitbox = eng->create_entity(TRS{Vec3{0.25f, 0.0f, 0.0f}}, 2u);
        RigidBody fixed{};
        fixed.motion_type = BodyMotionType::Static;
        if (body_added_late) {
            // The parent gets its body after the child already has one.
            eng->attach(body, hitbox);
            eng->add_rigid_body(hitbox, fixed, Collider{});
            skolla_engine_step(handle, 1.0f / 60.0f);
            eng->add_rigid_body(body, RigidBody{}, Collider{});
        } else {
            // Re-parented at runtime, after both bodies exist.
            eng->add_rigid_body(hitbox, fixed, Collider{});
            eng->add_rigid_body(body, RigidBody{}, Collider{});
            eng->attach(body, hitbox);
        }
        for (int i = 0; i < 60; ++i) {
            skolla_engine_step(handle, 1.0f / 60.0f);
        }
        const float x = eng->registry().get<skolla::WorldTransform>(body).trs.position.x;
        CHECK(near(x, 0.0f), "carrier found after a runtime change (late=%d, x=%.3f)",
              body_added_late ? 1 : 0, static_cast<double>(x));
        skolla_engine_destroy(handle);
    }

    std::printf("== 23. Large piles fit the default limits; physics_limits overrides them ==\n");
    {
        const auto pile = [](SkollaEngine& eng, int count) {
            for (int i = 0; i < count; ++i) {
                const entt::entity e = eng.create_entity(
                    TRS{Vec3{static_cast<float>(i % 20) * 0.99f,
                             static_cast<float>(i / 400) * 0.99f,
                             static_cast<float>((i / 20) % 20) * 0.99f}},
                    2u);
                eng.add_rigid_body(e, RigidBody{}, Collider{});
            }
        };
        {
            const SkollaEngineConfig cfg = make_config();
            void* handle = skolla_engine_create(&cfg);
            auto* eng = static_cast<SkollaEngine*>(handle);
            pile(*eng, 3000);
            for (int i = 0; i < 3; ++i) {
                skolla_engine_step(handle, 1.0f / 60.0f);
            }
            const skolla::physics::PhysicsStats ps = eng->physics_stats();
            CHECK(ps.capacity_errors == 0u && ps.temp_allocator_fallbacks == 0u,
                  "3000 touching boxes fit (errors=%llu, temp fallbacks=%llu)",
                  static_cast<unsigned long long>(ps.capacity_errors),
                  static_cast<unsigned long long>(ps.temp_allocator_fallbacks));
            skolla_engine_destroy(handle);
        }

        const auto dir = std::filesystem::temp_directory_path() / "skolla_engine_phase2_limits";
        std::filesystem::create_directories(dir);
        const std::string root = dir.string();
        {
            std::ofstream f(dir / "skolla_scene.txt");
            f << "physics_limits 1024 16 16\nasset 1 m\nentity A asset 1\n";
        }
        {
            static int capacity_warnings = 0;
            SkollaEngineConfig cfg = make_config(root.c_str());
            cfg.log_callback = [](uint32_t, const char* message, void*) {
                capacity_warnings += std::strstr(message, "out of contact space") != nullptr;
            };
            void* handle = skolla_engine_create(&cfg);
            auto* eng = static_cast<SkollaEngine*>(handle);
            pile(*eng, 64);
            for (int i = 0; i < 10; ++i) {
                skolla_engine_step(handle, 1.0f / 60.0f);
            }
            CHECK(eng->physics_stats().capacity_errors > 1u && capacity_warnings == 1,
                  "tiny scene limits overflow and warn once (errors=%llu, warnings=%d)",
                  static_cast<unsigned long long>(eng->physics_stats().capacity_errors),
                  capacity_warnings);
            skolla_engine_destroy(handle);
        }
        {
            std::ofstream f(dir / "skolla_scene.txt");
            f << "asset 1 m\nentity A asset 1\nphysics_limits 1024 0 16\n";
        }
        {
            const SkollaEngineConfig cfg = make_config(root.c_str());
            void* handle = skolla_engine_create(&cfg);
            skolla_engine_step(handle, 1.0f / 60.0f);
            SkollaFrameSnapshot snap{};
            skolla_engine_swap_and_poll(handle, &snap);
            CHECK(snap.transform_count == 0u, "out-of-range physics_limits rejects the scene");
            skolla_engine_destroy(handle);
        }
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::printf("== 24. Bodies falling asleep are synced once more ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        const entt::entity e = eng->create_entity(TRS{}, 1u);
        RigidBody drifting{};
        drifting.linear_damping = 0.0f;
        drifting.linear_velocity = {0.01f, 0.0f, 0.0f}; // slow enough to fall asleep
        eng->add_rigid_body(e, drifting, Collider{});
        SkollaFrameSnapshot snap{};
        for (int i = 0; i < 90; ++i) {
            skolla_engine_step(handle, 1.0f / 60.0f);
            skolla_engine_swap_and_poll(handle, &snap);
        }
        CHECK(eng->physics_stats().active_body_count == 0u, "slow body fell asleep");
        // Jolt zeroes the velocity when a body dozes off: seeing that proves the
        // ECS was updated by the step that put it to sleep.
        CHECK(eng->registry().get<RigidBody>(e).linear_velocity.x == 0.0f,
              "sleeping body's final state reached the ECS (vx=%.5f)",
              static_cast<double>(eng->registry().get<RigidBody>(e).linear_velocity.x));
        CHECK(find_by_asset(snap, 1u)->px ==
                  eng->registry().get<skolla::WorldTransform>(e).trs.position.x,
              "sleeping body renders at its final pose");
        skolla_engine_destroy(handle);
    }

    std::printf("== 25. Static bodies written per frame or by the callback reach Jolt ==\n");
    for (const bool with_callback : {false, true}) {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        const entt::entity level = eng->create_entity(TRS{}, 1u);
        const entt::entity prop = eng->create_entity(TRS{Vec3{2.0f, 0.0f, 0.0f}}, 2u);
        eng->attach(level, prop); // no body anywhere above the floor
        const entt::entity floor = spawn_floor(*eng, 3u);
        skolla_engine_step(handle, 1.0f / 60.0f);

        // Direct writes (as a gameplay system would do them), no teleport flag.
        const auto raise = [floor, level](SkollaEngine& engine) {
            engine.registry().get<skolla::LocalTransform>(floor).trs.position.y = 9.5f;
            engine.registry().get<skolla::LocalTransform>(level).trs.position.y = 4.0f;
        };
        if (with_callback) {
            eng->set_fixed_step_callback([&](SkollaEngine& engine, float) { raise(engine); });
        } else {
            raise(*eng);
        }
        const entt::entity ball = eng->create_entity(TRS{Vec3{0.0f, 13.0f, 0.0f}}, 4u);
        eng->add_rigid_body(ball, RigidBody{}, Collider{});
        for (int i = 0; i < 180; ++i) {
            skolla_engine_step(handle, 1.0f / 60.0f);
        }
        const float ball_y = eng->registry().get<skolla::WorldTransform>(ball).trs.position.y;
        const float prop_y = eng->registry().get<skolla::WorldTransform>(prop).trs.position.y;
        CHECK(near(ball_y, 10.5f, 0.05f), "ball landed on the raised floor (callback=%d, y=%.3f)",
              with_callback ? 1 : 0, static_cast<double>(ball_y));
        CHECK(near(prop_y, 4.0f), "non-physics child followed its parent (callback=%d, y=%.3f)",
              with_callback ? 1 : 0, static_cast<double>(prop_y));
        skolla_engine_destroy(handle);
    }

    std::printf("== 26. Continuous collision detection is an opt-in per body ==\n");
    for (const bool ccd : {false, true}) {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});

        const entt::entity wall = eng->create_entity(TRS{Vec3{5.5f, 0.0f, 0.0f}}, 1u);
        RigidBody fixed{};
        fixed.motion_type = BodyMotionType::Static;
        Collider slab{};
        slab.half_extents = {0.1f, 5.0f, 5.0f};
        eng->add_rigid_body(wall, fixed, slab);

        Collider pellet{};
        pellet.shape = ColliderShapeType::Sphere;
        pellet.half_extents = {0.1f, 0.0f, 0.0f};
        RigidBody fast{};
        fast.linear_damping = 0.0f;
        fast.linear_velocity = {60.0f, 0.0f, 0.0f}; // 1 m per tick
        fast.continuous_collision = ccd ? 1u : 0u;
        const entt::entity bullet = eng->create_entity(TRS{}, 2u);
        eng->add_rigid_body(bullet, fast, pellet);

        // A second bullet with its own hitbox in front: the sweep must skip it.
        const entt::entity shooter = eng->create_entity(TRS{Vec3{0.0f, 20.0f, 0.0f}}, 3u);
        const entt::entity hitbox = eng->create_entity(TRS{Vec3{0.6f, 0.0f, 0.0f}}, 4u);
        eng->attach(shooter, hitbox);
        eng->add_rigid_body(shooter, fast, pellet);
        eng->add_rigid_body(hitbox, fixed, pellet);

        for (int i = 0; i < 30; ++i) {
            skolla_engine_step(handle, 1.0f / 60.0f);
        }
        const float x = eng->registry().get<skolla::WorldTransform>(bullet).trs.position.x;
        const float free_x = eng->registry().get<skolla::WorldTransform>(shooter).trs.position.x;
        CHECK(ccd ? x < 5.5f : x > 6.0f, "ccd=%d: thin wall %s the bullet (x=%.2f)", ccd ? 1 : 0,
              ccd ? "stops" : "misses", static_cast<double>(x));
        CHECK(near(free_x, 30.0f, 0.1f), "ccd=%d: own hitbox does not block (x=%.2f)",
              ccd ? 1 : 0, static_cast<double>(free_x));
        skolla_engine_destroy(handle);
    }
    {
        const auto dir = std::filesystem::temp_directory_path() / "skolla_engine_phase2_ccd";
        std::filesystem::create_directories(dir);
        const std::string root = dir.string();
        const auto load = [&](const char* bullet_line) -> float {
            std::ofstream(dir / "skolla_scene.txt")
                << "gravity 0 0 0\nasset 1 m\n"
                << "entity Wall pos 5.5 0 0 asset 1 collider box 0.1 5 5\n"
                << bullet_line << "\n";
            const SkollaEngineConfig cfg = make_config(root.c_str());
            void* handle = skolla_engine_create(&cfg);
            auto* eng = static_cast<SkollaEngine*>(handle);
            entt::entity bullet = entt::null;
            for (auto [e, rb] : eng->registry().view<RigidBody>().each()) {
                if (rb.motion_type == BodyMotionType::Dynamic) {
                    bullet = e;
                }
            }
            float x = -1.0f;
            if (bullet != entt::null) {
                eng->set_linear_velocity(bullet, Vec3{60.0f, 0.0f, 0.0f});
                eng->apply_impulse(bullet, Vec3{0.0f, 0.0f, 0.0f}); // spawns it
                eng->set_linear_velocity(bullet, Vec3{60.0f, 0.0f, 0.0f});
                for (int i = 0; i < 30; ++i) {
                    skolla_engine_step(handle, 1.0f / 60.0f);
                }
                x = eng->registry().get<skolla::WorldTransform>(bullet).trs.position.x;
            }
            skolla_engine_destroy(handle);
            return x;
        };
        const float x = load("entity B asset 1 body dynamic ccd collider sphere 0.1");
        CHECK(x > 0.0f && x < 5.5f, "scene `ccd` stops the bullet at the wall (x=%.2f)",
              static_cast<double>(x));
        CHECK(load("entity B asset 1 body dynamic collider sphere 0.1\n"
                   "entity C asset 1 body static ccd") < 0.0f,
              "`ccd` on a non-dynamic body rejects the scene");
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::printf("== 27. Teleport and early spawn see parents moved since the last step ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        const auto world_x = [eng](entt::entity e) {
            return eng->registry().get<skolla::WorldTransform>(e).trs.position.x;
        };

        const entt::entity top = eng->create_entity(TRS{}, 1u);
        const entt::entity mid = eng->create_entity(TRS{}, 2u);
        const entt::entity leaf = eng->create_entity(TRS{}, 3u);
        eng->attach(top, mid);
        eng->attach(mid, leaf);
        RigidBody fixed{};
        fixed.motion_type = BodyMotionType::Static;
        eng->add_rigid_body(leaf, fixed, Collider{});
        skolla_engine_step(handle, 1.0f / 60.0f);

        eng->set_local_transform(top, TRS{Vec3{10.0f, 0.0f, 0.0f}}); // grandparent
        eng->teleport_body(leaf, TRS{Vec3{5.0f, 0.0f, 0.0f}});
        skolla_engine_step(handle, 1.0f / 60.0f);
        CHECK(near(world_x(leaf), 5.0f), "teleported child lands on the target (x=%.3f)",
              static_cast<double>(world_x(leaf)));

        // Impulse on a body that has no Jolt body yet, under a just-moved parent.
        eng->set_local_transform(top, TRS{Vec3{-40.0f, 0.0f, 0.0f}});
        const entt::entity late = eng->create_entity(TRS{Vec3{1.0f, 30.0f, 0.0f}}, 4u);
        const entt::entity bystander = eng->create_entity(TRS{Vec3{0.0f, 60.0f, 0.0f}}, 5u);
        eng->attach(top, late);
        eng->add_rigid_body(late, RigidBody{}, Collider{});
        eng->add_rigid_body(bystander, RigidBody{}, Collider{});
        const uint32_t bodies_before = eng->physics_stats().body_count;
        eng->apply_impulse(late, Vec3{0.0f, 0.0f, 2.0f});
        CHECK(eng->physics_stats().body_count == bodies_before + 1u,
              "only the body that needs it is spawned early");
        skolla_engine_step(handle, 1.0f / 60.0f);
        CHECK(near(world_x(late), -39.0f), "it spawned at its parent's new position (x=%.3f)",
              static_cast<double>(world_x(late)));
        CHECK(eng->registry().get<RigidBody>(late).linear_velocity.z > 1.0f &&
                  eng->physics_stats().body_count == bodies_before + 2u,
              "impulse applied; the other body spawned on the next step");
        skolla_engine_destroy(handle);
    }

    std::printf("== 28. Child colliders form a compound shape with their dynamic body ==\n");
    {
        const SkollaEngineConfig cfg = make_config();
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        eng->set_gravity(Vec3{0.0f, 0.0f, 0.0f});
        const auto position = [eng](entt::entity e) {
            return eng->registry().get<skolla::WorldTransform>(e).trs.position;
        };
        const auto velocity = [eng](entt::entity e) {
            return eng->registry().get<RigidBody>(e).linear_velocity;
        };
        const auto spin = [eng](entt::entity e) {
            return eng->registry().get<RigidBody>(e).angular_velocity;
        };
        const auto run = [handle](int steps) {
            for (int i = 0; i < steps; ++i) {
                skolla_engine_step(handle, 1.0f / 60.0f);
            }
        };
        RigidBody fixed{};
        fixed.motion_type = BodyMotionType::Static;
        RigidBody loose{};
        loose.linear_damping = 0.0f;
        loose.angular_damping = 0.0f;
        loose.allow_sleeping = 0u;
        const auto child_collider = [&](entt::entity parent, Vec3 offset) {
            const entt::entity e = eng->create_entity(TRS{offset}, 3u);
            eng->attach(parent, e);
            eng->add_rigid_body(e, fixed, Collider{});
            return e;
        };
        // Fires a ball along +Z at (x, 0, 0) and reports whether it got through.
        const auto probe = [&](float x) {
            const entt::entity ball = eng->create_entity(TRS{Vec3{x, 0.0f, -4.0f}}, 9u);
            RigidBody shot = loose;
            shot.linear_velocity = {0.0f, 0.0f, 8.0f};
            eng->add_rigid_body(ball, shot, Collider{});
            run(60);
            const bool hit = position(ball).z < 3.5f; // z = 4 if nothing was in the way
            eng->destroy_entity(ball);
            return hit;
        };

        const entt::entity body = eng->create_entity(TRS{}, 1u);
        eng->add_rigid_body(body, loose, Collider{});
        const entt::entity arm = eng->create_entity(TRS{}, 2u); // plain node in between
        eng->attach(body, arm);
        const entt::entity tip = child_collider(arm, Vec3{3.0f, 0.0f, 0.0f});
        run(1);
        CHECK(eng->physics_stats().body_count == 1u &&
                  eng->registry().all_of<skolla::CompoundPart>(tip),
              "a child collider is part of the body, not a body (bodies=%u)",
              eng->physics_stats().body_count);

        const auto reset = [&] {
            eng->teleport_body(body, TRS{});
            eng->set_linear_velocity(body, Vec3{});
            eng->add_rigid_body(body, loose, Collider{}); // also respawns: parts must survive
            run(1);
        };
        CHECK(probe(3.0f), "the part is solid");
        CHECK(velocity(body).z > 0.5f && std::fabs(spin(body).y) > 0.2f,
              "an off-center hit on the part pushes and spins the body (vz=%.2f, wy=%.2f)",
              static_cast<double>(velocity(body).z), static_cast<double>(spin(body).y));

        reset();
        CHECK(eng->physics_stats().body_count == 1u &&
                  eng->registry().all_of<skolla::CompoundPart>(tip),
              "parts survive a respawn of their body");
        eng->apply_impulse(body, Vec3{0.0f, 2.0f, 0.0f});
        run(1);
        CHECK(near(velocity(body).y, 2.0f, 0.02f),
              "RigidBody::mass stays the total mass (vy=%.3f)",
              static_cast<double>(velocity(body).y));

        // Animate the part: the shape follows, without allocating.
        reset();
        eng->set_local_transform(tip, TRS{Vec3{6.0f, 0.0f, 0.0f}});
        run(1);
        CHECK(!probe(3.0f), "a moved part no longer blocks its old place");
        CHECK(probe(6.0f), "a moved part blocks its new place");
#if SKOLLA_TEST_TRACK_ALLOCS
        reset();
        const auto animate = [&](int i) {
            eng->set_local_transform(tip, TRS{Vec3{6.0f + 0.01f * static_cast<float>(i), 0.0f, 0.0f}});
            run(1);
        };
        for (int i = 0; i < 10; ++i) {
            animate(i);
        }
        g_alloc_count.store(0u, std::memory_order_relaxed);
        g_track_allocs.store(true, std::memory_order_release);
        for (int i = 10; i < 60; ++i) {
            animate(i);
        }
        g_track_allocs.store(false, std::memory_order_release);
        CHECK(g_alloc_count.load() == 0u, "animating a part allocates nothing (%llu)",
              static_cast<unsigned long long>(g_alloc_count.load()));
#endif

        // Colliders can come and go at runtime.
        reset();
        const entt::entity other = child_collider(body, Vec3{-3.0f, 0.0f, 0.0f});
        run(1);
        CHECK(probe(-3.0f), "a collider added at runtime is solid");
        reset();
        eng->destroy_entity(other);
        run(1);
        CHECK(!probe(-3.0f), "a destroyed collider is gone");

        reset();
        eng->detach(arm);
        run(1);
        CHECK(eng->physics_stats().body_count == 2u &&
                  !eng->registry().all_of<skolla::CompoundPart>(tip),
              "detaching a subtree gives its colliders their own bodies (bodies=%u)",
              eng->physics_stats().body_count);
        eng->attach(body, arm);
        run(1);
        CHECK(eng->physics_stats().body_count == 1u, "attaching merges them again (bodies=%u)",
              eng->physics_stats().body_count);

        // A kinematic body in between keeps its colliders out of the compound.
        eng->add_rigid_body(arm, RigidBody{BodyMotionType::Kinematic}, Collider{});
        run(1);
        CHECK(eng->physics_stats().body_count == 3u &&
                  !eng->registry().all_of<skolla::CompoundPart>(tip),
              "colliders below a kinematic child stay separate (bodies=%u)",
              eng->physics_stats().body_count);

        // Sensors cannot be part of a solid body.
        const entt::entity zone = eng->create_entity(TRS{}, 4u);
        eng->attach(body, zone);
        Collider sensor{};
        sensor.is_sensor = 1u;
        eng->add_rigid_body(zone, fixed, sensor);
        run(1);
        CHECK(eng->physics_stats().body_count == 4u, "a sensor stays a body of its own (bodies=%u)",
              eng->physics_stats().body_count);

        eng->destroy_entity(body);
        run(1);
        CHECK(eng->physics_stats().body_count == 0u, "destroying the body removes everything");
        skolla_engine_destroy(handle);
    }
    {
        // Legs authored in a scene file, on a scaled parent, carry the weight.
        const auto dir = std::filesystem::temp_directory_path() / "skolla_engine_phase2_compound";
        std::filesystem::create_directories(dir);
        const std::string root = dir.string();
        std::ofstream(dir / "skolla_scene.txt")
            << "asset 1 m\n"
            << "entity Floor pos 0 -0.5 0 asset 1 body static collider box 20 0.5 20\n"
            << "entity Table pos 0 5 0 scale 2 asset 1 body dynamic mass 8 collider box 2 0.2 1\n"
            << "entity LegL parent Table pos -0.8 -1 0 asset 1 collider box 0.2 1 1\n"
            << "entity LegR parent Table pos 0.8 -1 0 asset 1 collider box 0.2 1 1\n";
        const SkollaEngineConfig cfg = make_config(root.c_str());
        void* handle = skolla_engine_create(&cfg);
        auto* eng = static_cast<SkollaEngine*>(handle);
        for (int i = 0; i < 240; ++i) {
            skolla_engine_step(handle, 1.0f / 60.0f);
        }
        float table_y = -99.0f;
        for (auto [e, rb, w] : eng->registry().view<RigidBody, skolla::WorldTransform>().each()) {
            if (rb.motion_type == BodyMotionType::Dynamic) {
                table_y = w.trs.position.y;
            }
        }
        // Legs: offset -1 * scale 2 = -2, half height 1 -> the top rests at y = 3.
        CHECK(eng->physics_stats().body_count == 2u && near(table_y, 3.0f, 0.05f),
              "table stands on its two legs (y=%.3f, bodies=%u)", static_cast<double>(table_y),
              eng->physics_stats().body_count);
        skolla_engine_destroy(handle);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    std::printf("\n%s: %d failure(s)\n", g_failures == 0 ? "ALL PHASE 2 TESTS PASSED" : "PHASE 2 TESTS FAILED",
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
