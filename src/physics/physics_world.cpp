/**
 * @file physics_world.cpp
 * @brief Jolt Physics backend implementation (strictly isolated TU).
 */

#include "physics/physics_world.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

// Jolt.h MUST always be the first Jolt header included.
#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/Memory.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Collision/Shape/Shape.h>
#include <Jolt/Physics/Collision/TransformedShape.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include "core/log.h"
#include "ecs/components.h"

namespace meta::physics {

namespace {

// ---------------------------------------------------------------------------
// Process-wide ref-counted Jolt initialization.
// ---------------------------------------------------------------------------
std::mutex g_jolt_init_mutex;
uint32_t g_jolt_ref_count = 0u;

void meta_jolt_trace(const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    META_LOG_INFO("[jolt] %s", buf);
}

#ifdef JPH_ENABLE_ASSERTS
bool meta_jolt_assert_failed(const char* expr, const char* msg, const char* file, JPH::uint line) {
    META_LOG_ERROR("[jolt assert] %s:%u: (%s) %s", file, static_cast<unsigned>(line), expr,
                   msg != nullptr ? msg : "");
    return true;
}
#endif

/** @brief RAII process-wide guard for Jolt Factory & registered types. */
class JoltGlobalGuard {
public:
    JoltGlobalGuard() {
        std::lock_guard<std::mutex> lock(g_jolt_init_mutex);
        if (g_jolt_ref_count == 0u) {
            JPH::RegisterDefaultAllocator();
            JPH::Trace = &meta_jolt_trace;
#ifdef JPH_ENABLE_ASSERTS
            JPH::AssertFailed = &meta_jolt_assert_failed;
#endif
            JPH::Factory::sInstance = new JPH::Factory();
            JPH::RegisterTypes();
        }
        ++g_jolt_ref_count;
    }

    ~JoltGlobalGuard() {
        std::lock_guard<std::mutex> lock(g_jolt_init_mutex);
        if (g_jolt_ref_count > 0u) {
            --g_jolt_ref_count;
            if (g_jolt_ref_count == 0u) {
                JPH::UnregisterTypes();
                delete JPH::Factory::sInstance;
                JPH::Factory::sInstance = nullptr;
            }
        }
    }

    JoltGlobalGuard(const JoltGlobalGuard&) = delete;
    JoltGlobalGuard& operator=(const JoltGlobalGuard&) = delete;
};

// ---------------------------------------------------------------------------
// Jolt object & broadphase collision layer configuration.
// ---------------------------------------------------------------------------
namespace layers {
constexpr JPH::ObjectLayer kNonMoving = 0;
constexpr JPH::ObjectLayer kMoving = 1;
constexpr JPH::ObjectLayer kNumLayers = 2;
} // namespace layers

namespace bp_layers {
constexpr JPH::BroadPhaseLayer kNonMoving(0);
constexpr JPH::BroadPhaseLayer kMoving(1);
constexpr JPH::uint kNumLayers = 2;
} // namespace bp_layers

class MetaObjectLayerPairFilter final : public JPH::ObjectLayerPairFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer a, JPH::ObjectLayer b) const override {
        switch (a) {
        case layers::kNonMoving:
            return b == layers::kMoving;
        case layers::kMoving:
            return true;
        default:
            return false;
        }
    }
};

class MetaBroadPhaseLayerInterface final : public JPH::BroadPhaseLayerInterface {
public:
    MetaBroadPhaseLayerInterface() {
        object_to_bp_[layers::kNonMoving] = bp_layers::kNonMoving;
        object_to_bp_[layers::kMoving] = bp_layers::kMoving;
    }

    JPH::uint GetNumBroadPhaseLayers() const override { return bp_layers::kNumLayers; }

    JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer layer) const override {
        return object_to_bp_[layer < layers::kNumLayers ? layer : layers::kMoving];
    }

#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
    const char* GetBroadPhaseLayerName(JPH::BroadPhaseLayer layer) const override {
        switch (static_cast<JPH::BroadPhaseLayer::Type>(layer)) {
        case 0: return "NON_MOVING";
        case 1: return "MOVING";
        default: return "UNKNOWN";
        }
    }
#endif

private:
    JPH::BroadPhaseLayer object_to_bp_[layers::kNumLayers];
};

class MetaObjectVsBroadPhaseLayerFilter final : public JPH::ObjectVsBroadPhaseLayerFilter {
public:
    bool ShouldCollide(JPH::ObjectLayer obj_layer, JPH::BroadPhaseLayer bp_layer) const override {
        switch (obj_layer) {
        case layers::kNonMoving:
            return bp_layer == bp_layers::kMoving;
        case layers::kMoving:
            return true;
        default:
            return false;
        }
    }
};

class MetaContactListener final : public JPH::ContactListener {
public:
    void OnContactAdded(const JPH::Body& /*b1*/, const JPH::Body& /*b2*/,
                        const JPH::ContactManifold& /*manifold*/,
                        JPH::ContactSettings& /*settings*/) override {
        contacts_added.fetch_add(1u, std::memory_order_relaxed);
    }

    void OnContactPersisted(const JPH::Body& /*b1*/, const JPH::Body& /*b2*/,
                            const JPH::ContactManifold& /*manifold*/,
                            JPH::ContactSettings& /*settings*/) override {
        contacts_persisted.fetch_add(1u, std::memory_order_relaxed);
    }

    void OnContactRemoved(const JPH::SubShapeIDPair& /*pair*/) override {
        contacts_removed.fetch_add(1u, std::memory_order_relaxed);
    }

    std::atomic<uint64_t> contacts_added{0u};
    std::atomic<uint64_t> contacts_persisted{0u};
    std::atomic<uint64_t> contacts_removed{0u};
};

// ---------------------------------------------------------------------------
// Conversion helpers (both sides are canonical Right-Handed Y-up meters).
// ---------------------------------------------------------------------------
inline JPH::Vec3 to_jph_vec3(const math::Vec3& v) noexcept {
    return JPH::Vec3(v.x, v.y, v.z);
}

inline JPH::RVec3 to_jph_rvec3(const math::Vec3& v) noexcept {
    return JPH::RVec3(v.x, v.y, v.z);
}

inline JPH::Quat to_jph_quat(const math::Quat& q) noexcept {
    const math::Quat n = math::quat_normalize(q);
    return JPH::Quat(n.x, n.y, n.z, n.w);
}

inline math::Vec3 from_jph_vec3(JPH::Vec3Arg v) noexcept {
    return math::Vec3{v.GetX(), v.GetY(), v.GetZ()};
}

inline math::Vec3 from_jph_rvec3(JPH::RVec3Arg v) noexcept {
    return math::Vec3{static_cast<float>(v.GetX()), static_cast<float>(v.GetY()),
                      static_cast<float>(v.GetZ())};
}

inline math::Quat from_jph_quat(JPH::QuatArg q) noexcept {
    return math::Quat{q.GetX(), q.GetY(), q.GetZ(), q.GetW()};
}

inline JPH::EMotionType to_jph_motion(BodyMotionType mt) noexcept {
    switch (mt) {
    case BodyMotionType::Static:    return JPH::EMotionType::Static;
    case BodyMotionType::Kinematic: return JPH::EMotionType::Kinematic;
    case BodyMotionType::Dynamic:   return JPH::EMotionType::Dynamic;
    }
    return JPH::EMotionType::Dynamic;
}

inline JPH::ShapeRefC create_shape(const Collider& col) {
    constexpr float kMinDim = 1e-3f;
    switch (col.shape) {
    case ColliderShapeType::Sphere: {
        const float radius = std::max(kMinDim, col.half_extents.x);
        return new JPH::SphereShape(radius);
    }
    case ColliderShapeType::Capsule: {
        const float radius = std::max(kMinDim, col.half_extents.x);
        const float half_h = std::max(kMinDim, col.half_extents.y);
        return new JPH::CapsuleShape(half_h, radius);
    }
    case ColliderShapeType::Box:
    default: {
        const float hx = std::max(kMinDim, col.half_extents.x);
        const float hy = std::max(kMinDim, col.half_extents.y);
        const float hz = std::max(kMinDim, col.half_extents.z);
        const float min_extent = std::min({hx, hy, hz});
        const float convex_radius = std::min(JPH::cDefaultConvexRadius, 0.5f * min_extent);
        return new JPH::BoxShape(JPH::Vec3(hx, hy, hz), convex_radius);
    }
    }
}

/**
 * @brief Pre-allocated stack temp allocator with graceful heap fallback and
 *        fallback counter so tests can prove zero steady-state temp overflows.
 */
class MetaTempAllocator final : public JPH::TempAllocator {
public:
    explicit MetaTempAllocator(size_t size_bytes) : primary_(size_bytes) {}

    void* Allocate(JPH::uint size) override {
        if (size == 0u) {
            return nullptr;
        }
        if (primary_.CanAllocate(size)) {
            return primary_.Allocate(size);
        }
        fallbacks_.fetch_add(1u, std::memory_order_relaxed);
        return fallback_.Allocate(size);
    }

    void Free(void* address, JPH::uint size) override {
        if (address == nullptr) {
            return;
        }
        if (primary_.OwnsMemory(address)) {
            primary_.Free(address, size);
        } else {
            fallback_.Free(address, size);
        }
    }

    [[nodiscard]] uint64_t fallback_count() const noexcept {
        return fallbacks_.load(std::memory_order_relaxed);
    }

private:
    JPH::TempAllocatorImpl   primary_;
    JPH::TempAllocatorMalloc fallback_;
    std::atomic<uint64_t>    fallbacks_{0u};
};

// Spawns accumulated before a full broadphase rebuild is worth its cost
// (Jolt already updates the tree incrementally every step).
constexpr uint32_t kOptimizeBroadPhaseThreshold = 64u;

/**
 * @brief Jolt never wakes sleeping bodies when a neighbour is removed or
 *        teleported, so do it explicitly around the affected bounds.
 */
void wake_around(JPH::BodyInterface& bi, const JPH::BodyID& id) {
    JPH::AABox bounds = bi.GetTransformedShape(id).GetWorldSpaceBounds();
    bounds.ExpandBy(JPH::Vec3::sReplicate(0.1f));
    bi.ActivateBodiesInAABox(bounds, JPH::BroadPhaseLayerFilter{}, JPH::ObjectLayerFilter{});
}

} // namespace

struct PhysicsWorld::Impl {
    // Declared first: global Jolt types outlive PhysicsSystem, TempAllocator, and JobSystem.
    JoltGlobalGuard global_guard;

    MetaBroadPhaseLayerInterface      bp_layer_interface;
    MetaObjectVsBroadPhaseLayerFilter obj_vs_bp_filter;
    MetaObjectLayerPairFilter         obj_vs_obj_filter;
    MetaContactListener               contact_listener;

    std::unique_ptr<MetaTempAllocator>      temp_allocator;
    std::unique_ptr<JPH::JobSystem>         job_system;
    JPH::PhysicsSystem                      physics_system;

    uint32_t collision_steps = 1u;
    uint32_t added_since_optimize = 0u;
    bool     optimized_once = false;
    bool     capacity_warned = false;

    explicit Impl(const PhysicsWorldConfig& cfg)
        : collision_steps(std::max(1u, cfg.collision_steps)) {
        temp_allocator = std::make_unique<MetaTempAllocator>(
            std::max(cfg.temp_allocator_bytes, 64u * 1024u));

        const uint32_t hw = std::thread::hardware_concurrency();
        const uint32_t max_workers = (hw > 1u) ? (hw - 1u) : 0u;
        const uint32_t workers = std::min(cfg.worker_threads, max_workers);
        if (workers == 0u) {
            job_system = std::make_unique<JPH::JobSystemSingleThreaded>(JPH::cMaxPhysicsJobs);
        } else {
            job_system = std::make_unique<JPH::JobSystemThreadPool>(
                JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, static_cast<int>(workers));
        }

        physics_system.Init(cfg.max_bodies,
                            0u, // auto body mutex count
                            cfg.max_body_pairs,
                            cfg.max_contact_constraints,
                            bp_layer_interface,
                            obj_vs_bp_filter,
                            obj_vs_obj_filter);

        physics_system.SetGravity(to_jph_vec3(cfg.gravity));
        physics_system.SetContactListener(&contact_listener);
    }
};

PhysicsWorld::PhysicsWorld(const PhysicsWorldConfig& config)
    : impl_(std::make_unique<Impl>(config)) {}

PhysicsWorld::~PhysicsWorld() = default;

uint32_t PhysicsWorld::sync_spawns(entt::registry& registry) {
    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    uint32_t spawned = 0u;

    auto view = registry.view<const RigidBody, const Collider, const WorldTransform>(
        entt::exclude<PhysicsBodyHandle>);

    for (const entt::entity e : view) {
        const auto& rb = view.get<const RigidBody>(e);
        const auto& col = view.get<const Collider>(e);
        const auto& world = view.get<const WorldTransform>(e).trs;

        if (!math::is_finite(world) || !math::is_finite(rb.linear_velocity) ||
            !math::is_finite(rb.angular_velocity) || !math::is_finite(col.half_extents)) {
            META_LOG_ERROR("physics: non-finite spawn state for entity %u; body not created",
                           static_cast<uint32_t>(entt::to_integral(e)));
            // An invalid handle stops the spawn being retried every step.
            registry.emplace<PhysicsBodyHandle>(e);
            continue;
        }

        const JPH::ShapeRefC shape = create_shape(col);
        const JPH::ObjectLayer layer =
            (rb.motion_type == BodyMotionType::Static) ? layers::kNonMoving : layers::kMoving;

        JPH::BodyCreationSettings settings(shape, to_jph_rvec3(world.position),
                                           to_jph_quat(world.rotation),
                                           to_jph_motion(rb.motion_type), layer);

        settings.mFriction = std::max(0.0f, col.friction);
        settings.mRestitution = std::clamp(col.restitution, 0.0f, 1.0f);
        settings.mLinearDamping = std::max(0.0f, rb.linear_damping);
        settings.mAngularDamping = std::max(0.0f, rb.angular_damping);
        settings.mGravityFactor = rb.gravity_factor;
        settings.mAllowSleeping = (rb.allow_sleeping != 0u);
        settings.mIsSensor = (col.is_sensor != 0u);
        settings.mLinearVelocity = to_jph_vec3(rb.linear_velocity);
        settings.mAngularVelocity = to_jph_vec3(rb.angular_velocity);
        settings.mUserData = static_cast<JPH::uint64>(entt::to_integral(e));

        if (rb.motion_type == BodyMotionType::Dynamic) {
            settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
            settings.mMassPropertiesOverride.mMass = (rb.mass > 1e-4f) ? rb.mass : 1.0f;

            JPH::EAllowedDOFs dofs = JPH::EAllowedDOFs::TranslationX |
                                     JPH::EAllowedDOFs::TranslationY |
                                     JPH::EAllowedDOFs::TranslationZ;
            if (rb.lock_rotation_x == 0u) {
                dofs |= JPH::EAllowedDOFs::RotationX;
            }
            if (rb.lock_rotation_y == 0u) {
                dofs |= JPH::EAllowedDOFs::RotationY;
            }
            if (rb.lock_rotation_z == 0u) {
                dofs |= JPH::EAllowedDOFs::RotationZ;
            }
            settings.mAllowedDOFs = dofs;
        }

        const JPH::EActivation activation = (rb.motion_type == BodyMotionType::Static)
                                                ? JPH::EActivation::DontActivate
                                                : JPH::EActivation::Activate;

        const JPH::BodyID id = bi.CreateAndAddBody(settings, activation);
        if (id.IsInvalid()) {
            if (!impl_->capacity_warned) { // retried every step: log only once
                META_LOG_ERROR("physics: failed to create Jolt body for entity %u (max_bodies reached?)",
                               static_cast<uint32_t>(entt::to_integral(e)));
                impl_->capacity_warned = true;
            }
            continue;
        }
        impl_->capacity_warned = false;

        registry.emplace<PhysicsBodyHandle>(e, id.GetIndexAndSequenceNumber(), rb.motion_type,
                                            false, false, world.position, world.rotation);

        // Dynamic and Kinematic bodies participate in fixed-step render
        // interpolation; initialize PrevWorldTransform to spawn pose so the
        // first frame never streaks from the origin.
        if (rb.motion_type != BodyMotionType::Static) {
            registry.emplace_or_replace<PrevWorldTransform>(e, world);
        }

        ++spawned;
        ++impl_->added_since_optimize;
    }

    return spawned;
}

void PhysicsWorld::snapshot_kinematic_prev_transforms(entt::registry& registry) const {
    const JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    auto view = registry.view<const RigidBody, const PhysicsBodyHandle, PrevWorldTransform>();
    for (const entt::entity e : view) {
        if (view.get<const RigidBody>(e).motion_type != BodyMotionType::Kinematic) {
            continue;
        }
        const uint32_t raw_id = view.get<const PhysicsBodyHandle>(e).body_id;
        if (raw_id == PhysicsBodyHandle::kInvalidBodyId) {
            continue;
        }
        const JPH::BodyID id(raw_id);
        JPH::RVec3 pos;
        JPH::Quat rot;
        bi.GetPositionAndRotation(id, pos, rot);
        auto& prev = view.get<PrevWorldTransform>(e).trs;
        prev.position = from_jph_rvec3(pos);
        prev.rotation = from_jph_quat(rot);
        if (const auto* w = registry.try_get<const WorldTransform>(e)) {
            prev.scale = w->trs.scale;
        }
    }
}

void PhysicsWorld::apply_pose_changes(entt::registry& registry) {
    auto view = registry.view<PhysicsBodyHandle, const WorldTransform>();
    for (const entt::entity e : view) {
        auto& handle = view.get<PhysicsBodyHandle>(e);
        if (handle.body_id == PhysicsBodyHandle::kInvalidBodyId) {
            continue;
        }
        const auto& world = view.get<const WorldTransform>(e).trs;
        const bool is_static = handle.motion_type == BodyMotionType::Static;
        const bool static_moved =
            is_static && (!math::same_bits(world.position, handle.synced_position) ||
                          !math::same_bits(world.rotation, handle.synced_rotation));
        if (!handle.needs_teleport && !static_moved) {
            continue;
        }
        handle.needs_teleport = false;
        handle.synced_position = world.position;
        handle.synced_rotation = world.rotation;
        if (!math::is_finite(world)) {
            META_LOG_WARN("physics: ignored non-finite transform on entity %u",
                          static_cast<uint32_t>(entt::to_integral(e)));
            continue;
        }
        set_body_transform(handle.body_id, world.position, world.rotation);
        if (auto* prev = registry.try_get<PrevWorldTransform>(e)) {
            prev->trs = world;
        }
    }
}

void PhysicsWorld::track_kinematic_motion(entt::registry& registry, bool inside_fixed_tick) const {
    auto view = registry.view<PhysicsBodyHandle, const WorldTransform>();
    for (const entt::entity e : view) {
        auto& handle = view.get<PhysicsBodyHandle>(e);
        if (handle.motion_type != BodyMotionType::Kinematic) {
            continue;
        }
        const auto& world = view.get<const WorldTransform>(e).trs;
        if (math::same_bits(world.position, handle.synced_position) &&
            math::same_bits(world.rotation, handle.synced_rotation)) {
            continue;
        }
        handle.frame_driven = !inside_fixed_tick;
        handle.synced_position = world.position;
        handle.synced_rotation = world.rotation;
    }
}

void PhysicsWorld::sync_from_ecs(entt::registry& registry, float fixed_dt) {
    (void)sync_spawns(registry);
    apply_pose_changes(registry);

    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    auto view = registry.view<const PhysicsBodyHandle, const WorldTransform>();

    for (const entt::entity e : view) {
        const auto& handle = view.get<const PhysicsBodyHandle>(e);
        if (handle.body_id == PhysicsBodyHandle::kInvalidBodyId ||
            handle.motion_type != BodyMotionType::Kinematic || !(fixed_dt > 0.0f)) {
            continue;
        }
        const auto& world = view.get<const WorldTransform>(e).trs;
        if (!math::is_finite(world)) {
            continue;
        }
        // MoveKinematic computes exact linear/angular velocity over fixed_dt
        // so resting dynamic bodies inherit friction & collide without tunneling.
        bi.MoveKinematic(JPH::BodyID(handle.body_id), to_jph_rvec3(world.position),
                         to_jph_quat(world.rotation), fixed_dt);
    }

    const uint32_t added = impl_->added_since_optimize;
    if (added >= kOptimizeBroadPhaseThreshold || (added > 0u && !impl_->optimized_once)) {
        impl_->physics_system.OptimizeBroadPhase();
        impl_->added_since_optimize = 0u;
        impl_->optimized_once = true;
    }
}

void PhysicsWorld::step(float fixed_dt) {
    const JPH::EPhysicsUpdateError err = impl_->physics_system.Update(
        fixed_dt, static_cast<int>(impl_->collision_steps),
        impl_->temp_allocator.get(), impl_->job_system.get());
    if (err != JPH::EPhysicsUpdateError::None) {
        META_LOG_WARN("physics: Jolt Update returned error flags 0x%x",
                      static_cast<uint32_t>(err));
    }
}

void PhysicsWorld::sync_to_ecs(entt::registry& registry) {
    const JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    auto view = registry.view<RigidBody, const PhysicsBodyHandle, LocalTransform, WorldTransform>();

    for (const entt::entity e : view) {
        auto& rb = view.get<RigidBody>(e);
        if (rb.motion_type == BodyMotionType::Static) {
            continue;
        }
        const uint32_t raw_id = view.get<const PhysicsBodyHandle>(e).body_id;
        if (raw_id == PhysicsBodyHandle::kInvalidBodyId) {
            continue;
        }
        const JPH::BodyID id(raw_id);

        if (rb.motion_type == BodyMotionType::Kinematic) {
            rb.linear_velocity = from_jph_vec3(bi.GetLinearVelocity(id));
            rb.angular_velocity = from_jph_vec3(bi.GetAngularVelocity(id));
            continue;
        }

        // Dynamic body: read world pose & velocities back from Jolt.
        JPH::RVec3 pos;
        JPH::Quat rot;
        bi.GetPositionAndRotation(id, pos, rot);

        auto& world = view.get<WorldTransform>(e).trs;
        world.position = from_jph_rvec3(pos);
        world.rotation = from_jph_quat(rot);

        rb.linear_velocity = from_jph_vec3(bi.GetLinearVelocity(id));
        rb.angular_velocity = from_jph_vec3(bi.GetAngularVelocity(id));

        // Roots: local == world. Children get their LocalTransform from
        // update_world_transforms(), once every parent pose is final (a parent
        // body may not have been read back yet at this point).
        const auto* hnode = registry.try_get<const HierarchyNode>(e);
        if (hnode == nullptr || hnode->parent == entt::null) {
            view.get<LocalTransform>(e).trs = world;
        }
    }
}

void PhysicsWorld::destroy_body(uint32_t body_id_raw) noexcept {
    if (body_id_raw == PhysicsBodyHandle::kInvalidBodyId || !impl_) {
        return;
    }
    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    const JPH::BodyID id(body_id_raw);
    if (!bi.IsAdded(id)) {
        bi.DestroyBody(id);
        return;
    }
    JPH::AABox bounds = bi.GetTransformedShape(id).GetWorldSpaceBounds();
    bounds.ExpandBy(JPH::Vec3::sReplicate(0.1f));
    bi.RemoveBody(id);
    bi.DestroyBody(id);
    bi.ActivateBodiesInAABox(bounds, JPH::BroadPhaseLayerFilter{}, JPH::ObjectLayerFilter{});
}

void PhysicsWorld::apply_impulse(uint32_t body_id_raw, const math::Vec3& impulse) noexcept {
    if (body_id_raw == PhysicsBodyHandle::kInvalidBodyId || !impl_) {
        return;
    }
    impl_->physics_system.GetBodyInterfaceNoLock().AddImpulse(
        JPH::BodyID(body_id_raw), to_jph_vec3(impulse));
}

void PhysicsWorld::apply_force(uint32_t body_id_raw, const math::Vec3& force) noexcept {
    if (body_id_raw == PhysicsBodyHandle::kInvalidBodyId || !impl_) {
        return;
    }
    impl_->physics_system.GetBodyInterfaceNoLock().AddForce(
        JPH::BodyID(body_id_raw), to_jph_vec3(force));
}

void PhysicsWorld::set_linear_velocity(uint32_t body_id_raw, const math::Vec3& velocity) noexcept {
    if (body_id_raw == PhysicsBodyHandle::kInvalidBodyId || !impl_) {
        return;
    }
    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    const JPH::BodyID id(body_id_raw);
    bi.SetLinearVelocity(id, to_jph_vec3(velocity));
    bi.ActivateBody(id);
}

void PhysicsWorld::set_body_transform(uint32_t body_id_raw, const math::Vec3& position,
                                      const math::Quat& rotation) noexcept {
    if (body_id_raw == PhysicsBodyHandle::kInvalidBodyId || !impl_) {
        return;
    }
    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    const JPH::BodyID id(body_id_raw);
    wake_around(bi, id);
    bi.SetPositionAndRotation(id, to_jph_rvec3(position), to_jph_quat(rotation),
                              JPH::EActivation::Activate);
    wake_around(bi, id);
}

void PhysicsWorld::set_gravity(const math::Vec3& gravity) noexcept {
    if (!impl_ || impl_->physics_system.GetGravity() == to_jph_vec3(gravity)) {
        return;
    }
    impl_->physics_system.SetGravity(to_jph_vec3(gravity));
    // Sleeping bodies would otherwise ignore the new gravity.
    JPH::BodyIDVector bodies;
    impl_->physics_system.GetBodies(bodies);
    impl_->physics_system.GetBodyInterfaceNoLock().ActivateBodies(
        bodies.data(), static_cast<int>(bodies.size()));
}

math::Vec3 PhysicsWorld::gravity() const noexcept {
    if (!impl_) {
        return {0.0f, -9.81f, 0.0f};
    }
    return from_jph_vec3(impl_->physics_system.GetGravity());
}

PhysicsStats PhysicsWorld::stats() const noexcept {
    PhysicsStats s{};
    if (!impl_) {
        return s;
    }
    s.body_count = impl_->physics_system.GetNumBodies();
    s.active_body_count = impl_->physics_system.GetNumActiveBodies(JPH::EBodyType::RigidBody);
    s.contacts_added = impl_->contact_listener.contacts_added.load(std::memory_order_relaxed);
    s.contacts_persisted =
        impl_->contact_listener.contacts_persisted.load(std::memory_order_relaxed);
    s.contacts_removed = impl_->contact_listener.contacts_removed.load(std::memory_order_relaxed);
    s.temp_allocator_fallbacks = impl_->temp_allocator ? impl_->temp_allocator->fallback_count() : 0u;
    return s;
}

} // namespace meta::physics
