/**
 * @file physics_world.cpp
 * @brief Jolt Physics backend implementation (strictly isolated TU).
 */

#include "physics/physics_world.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

// Jolt.h MUST always be the first Jolt header included.
#include <Jolt/Jolt.h>

#include <Jolt/Core/Factory.h>
#include <Jolt/Core/JobSystemSingleThreaded.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Core/Memory.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Physics/Body/Body.h>
#include <Jolt/Physics/Body/BodyActivationListener.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyInterface.h>
#include <Jolt/Physics/Body/BodyLockInterface.h>
#include <Jolt/Physics/Collision/CollisionGroup.h>
#include <Jolt/Physics/Collision/GroupFilter.h>
#include <Jolt/Physics/Collision/Shape/Shape.h>
#include <Jolt/Physics/Collision/TransformedShape.h>
#include <Jolt/Physics/Collision/BroadPhase/BroadPhaseLayer.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/ObjectLayer.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/MutableCompoundShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/RegisterTypes.h>

#include "core/log.h"
#include "core/simulation_worker.h" // SKOLLA_HAS_THREADS
#include "ecs/components.h"
#include "ecs/hierarchy.h"

namespace skolla::physics {

namespace {

// ---------------------------------------------------------------------------
// Process-wide ref-counted Jolt initialization.
// ---------------------------------------------------------------------------
std::mutex g_jolt_init_mutex;
uint32_t g_jolt_ref_count = 0u;

void skolla_jolt_trace(const char* fmt, ...) {
    char buf[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    SKOLLA_LOG_INFO("[jolt] %s", buf);
}

#ifdef JPH_ENABLE_ASSERTS
bool skolla_jolt_assert_failed(const char* expr, const char* msg, const char* file, JPH::uint line) {
    // Jolt asserts when an Update runs out of pair/contact space, but also
    // returns that as an error which step() reports. Trapping here would kill
    // the host process in Debug builds.
    if (std::strcmp(expr, "errors == EPhysicsUpdateError::None") == 0) {
        return false;
    }
    SKOLLA_LOG_ERROR("[jolt assert] %s:%u: (%s) %s", file, static_cast<unsigned>(line), expr,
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
            JPH::Trace = &skolla_jolt_trace;
#ifdef JPH_ENABLE_ASSERTS
            JPH::AssertFailed = &skolla_jolt_assert_failed;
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

class SkollaObjectLayerPairFilter final : public JPH::ObjectLayerPairFilter {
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

class SkollaBroadPhaseLayerInterface final : public JPH::BroadPhaseLayerInterface {
public:
    SkollaBroadPhaseLayerInterface() {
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

class SkollaObjectVsBroadPhaseLayerFilter final : public JPH::ObjectVsBroadPhaseLayerFilter {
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

class SkollaContactListener final : public JPH::ContactListener {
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

/**
 * @brief Records the bodies that fall asleep during an Update, whose final pose
 *        still has to reach the ECS. Called from job threads.
 */
class SkollaSleepListener final : public JPH::BodyActivationListener {
public:
    void OnBodyActivated(const JPH::BodyID& /*id*/, JPH::uint64 /*user_data*/) override {}

    void OnBodyDeactivated(const JPH::BodyID& id, JPH::uint64 /*user_data*/) override {
        const size_t slot = count.fetch_add(1u, std::memory_order_relaxed);
        if (slot < ids.size()) {
            ids[slot] = id;
        }
    }

    std::vector<JPH::BodyID> ids; // sized once: no allocation inside Update
    std::atomic<size_t>      count{0u};
};

/**
 * @brief Set on carried bodies only. A carried body shares its carrier's group
 *        ID, so that pair never collides (the body would push its own parent).
 */
class SkollaCarrierGroupFilter final : public JPH::GroupFilter {
public:
    bool CanCollide(const JPH::CollisionGroup& a, const JPH::CollisionGroup& b) const override {
        return a.GetGroupID() != b.GetGroupID();
    }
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

/** @brief Shape identity: type plus clamped dimensions. */
struct ShapeKey {
    ColliderShapeType type;
    float             dims[3];

    bool operator==(const ShapeKey& o) const noexcept {
        return type == o.type && std::bit_cast<uint32_t>(dims[0]) == std::bit_cast<uint32_t>(o.dims[0]) &&
               std::bit_cast<uint32_t>(dims[1]) == std::bit_cast<uint32_t>(o.dims[1]) &&
               std::bit_cast<uint32_t>(dims[2]) == std::bit_cast<uint32_t>(o.dims[2]);
    }
};

struct ShapeKeyHash {
    size_t operator()(const ShapeKey& k) const noexcept {
        uint64_t h = static_cast<uint64_t>(k.type);
        for (const float d : k.dims) {
            h = (h ^ std::bit_cast<uint32_t>(d)) * 0x100000001B3ull;
        }
        return static_cast<size_t>(h);
    }
};

inline ShapeKey shape_key(const Collider& col) noexcept {
    const auto dim = [](float v) noexcept { return std::max(1e-3f, v); };
    switch (col.shape) {
    case ColliderShapeType::Sphere:
        return {col.shape, {dim(col.half_extents.x), 0.0f, 0.0f}};
    case ColliderShapeType::Capsule:
        return {col.shape, {dim(col.half_extents.x), dim(col.half_extents.y), 0.0f}};
    case ColliderShapeType::Box:
        break;
    }
    return {ColliderShapeType::Box,
            {dim(col.half_extents.x), dim(col.half_extents.y), dim(col.half_extents.z)}};
}

inline JPH::ShapeRefC create_shape(const ShapeKey& key) {
    switch (key.type) {
    case ColliderShapeType::Sphere:
        return new JPH::SphereShape(key.dims[0]);
    case ColliderShapeType::Capsule:
        return new JPH::CapsuleShape(key.dims[1], key.dims[0]);
    case ColliderShapeType::Box:
        break;
    }
    const float min_extent = std::min({key.dims[0], key.dims[1], key.dims[2]});
    const float convex_radius = std::min(JPH::cDefaultConvexRadius, 0.5f * min_extent);
    return new JPH::BoxShape(JPH::Vec3(key.dims[0], key.dims[1], key.dims[2]), convex_radius);
}

/** @brief Nearest ancestor with a Dynamic body, or null. */
entt::entity dynamic_ancestor(const entt::registry& registry, entt::entity e) {
    const auto* node = registry.try_get<HierarchyNode>(e);
    while (node != nullptr && node->parent != entt::null && registry.valid(node->parent)) {
        const entt::entity parent = node->parent;
        const auto* rb = registry.try_get<RigidBody>(parent);
        if (rb != nullptr && rb->motion_type == BodyMotionType::Dynamic &&
            registry.all_of<Collider>(parent)) {
            return parent;
        }
        node = registry.try_get<HierarchyNode>(parent);
    }
    return entt::null;
}

/**
 * @brief The Dynamic body whose compound shape a collider belongs to, or null.
 *
 * Like child colliders in other engines: a solid Static collider belongs to the
 * nearest ancestor that has a moving body, if that body is Dynamic. Kinematic
 * bodies and sensors stay bodies of their own.
 */
entt::entity compound_owner(const entt::registry& registry, entt::entity e) {
    const auto* rb = registry.try_get<RigidBody>(e);
    const auto* col = registry.try_get<Collider>(e);
    if (rb == nullptr || col == nullptr || rb->motion_type != BodyMotionType::Static ||
        col->is_sensor != 0u) {
        return entt::null;
    }
    const auto* node = registry.try_get<HierarchyNode>(e);
    while (node != nullptr && node->parent != entt::null && registry.valid(node->parent)) {
        const entt::entity parent = node->parent;
        const auto* prb = registry.try_get<RigidBody>(parent);
        const auto* pcol = registry.try_get<Collider>(parent);
        if (prb != nullptr && pcol != nullptr && prb->motion_type != BodyMotionType::Static) {
            const bool solid_dynamic =
                prb->motion_type == BodyMotionType::Dynamic && pcol->is_sensor == 0u;
            return solid_dynamic ? parent : entt::entity{entt::null};
        }
        node = registry.try_get<HierarchyNode>(parent);
    }
    return entt::null;
}

/**
 * @brief Pose of `part` in the body frame of its ancestor `owner`.
 *
 * Composed from local transforms, so it stays bit-identical while the owner
 * moves (a difference of world transforms would not).
 */
math::TRS part_pose(const entt::registry& registry, entt::entity part, entt::entity owner,
                    std::vector<entt::entity>& chain) {
    chain.clear();
    for (entt::entity e = part; e != owner;) {
        chain.push_back(e);
        const auto* node = registry.try_get<HierarchyNode>(e);
        if (node == nullptr || node->parent == entt::null) {
            break;
        }
        e = node->parent;
    }
    math::TRS pose{};
    pose.scale = registry.get<const WorldTransform>(owner).trs.scale;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        pose = math::compose(pose, registry.get<const LocalTransform>(*it).trs);
    }
    return pose;
}

JPH::EAllowedDOFs allowed_dofs(const RigidBody& rb) noexcept {
    JPH::EAllowedDOFs dofs = JPH::EAllowedDOFs::TranslationX | JPH::EAllowedDOFs::TranslationY |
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
    return dofs;
}

inline float body_mass(const RigidBody& rb) noexcept {
    return (rb.mass > 1e-4f) ? rb.mass : 1.0f;
}

inline JPH::CollisionGroup::GroupID group_id(entt::entity owner) noexcept {
    return static_cast<JPH::CollisionGroup::GroupID>(entt::to_integral(owner));
}

/**
 * @brief Pre-allocated stack temp allocator with graceful heap fallback and
 *        fallback counter so tests can prove zero steady-state temp overflows.
 */
class SkollaTempAllocator final : public JPH::TempAllocator {
public:
    explicit SkollaTempAllocator(size_t size_bytes) : primary_(size_bytes) {}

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

// An overfull world fails every step; do not log every one of them.
constexpr uint64_t kCapacityWarningInterval = 600u;

constexpr size_t kMinShapePurgeSize = 256u;

// Temp memory per contact constraint (Jolt needs about 500 bytes) and for
// everything else an Update allocates.
constexpr uint64_t kTempBytesPerContact = 640u;
constexpr uint64_t kTempBaseBytes = 4u * 1024u * 1024u;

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

    SkollaBroadPhaseLayerInterface      bp_layer_interface;
    SkollaObjectVsBroadPhaseLayerFilter obj_vs_bp_filter;
    SkollaObjectLayerPairFilter         obj_vs_obj_filter;
    SkollaContactListener               contact_listener;
    SkollaSleepListener                 sleep_listener;
    JPH::Ref<SkollaCarrierGroupFilter>  carrier_filter{new SkollaCarrierGroupFilter()};

    std::unique_ptr<SkollaTempAllocator>      temp_allocator;
    std::unique_ptr<JPH::JobSystem>         job_system;
    JPH::PhysicsSystem                      physics_system;

    std::unordered_map<ShapeKey, JPH::ShapeRefC, ShapeKeyHash> shapes;
    size_t shape_purge_size = kMinShapePurgeSize;

    // Scratch for sync_spawns() and the compound passes.
    std::vector<entt::entity> spawn_list;
    std::vector<entt::entity> owner_list;
    std::vector<entt::entity> subtree;
    std::vector<entt::entity> chain;
    bool material_warned = false;
    std::vector<JPH::BodyID>  static_ids;
    std::vector<JPH::BodyID>  moving_ids;

    uint32_t collision_steps = 1u;
    uint32_t added_since_optimize = 0u;
    bool     optimized_once = false;
    bool     capacity_warned = false;
    uint64_t capacity_errors = 0u;
    uint32_t max_body_pairs = 0u;
    uint32_t max_contact_constraints = 0u;

    explicit Impl(const PhysicsWorldConfig& cfg)
        : collision_steps(std::max(1u, cfg.collision_steps)),
          max_body_pairs(cfg.max_body_pairs),
          max_contact_constraints(cfg.max_contact_constraints) {
        const uint64_t temp_bytes = std::max<uint64_t>(
            cfg.temp_allocator_bytes,
            kTempBaseBytes + kTempBytesPerContact * cfg.max_contact_constraints);
        temp_allocator = std::make_unique<SkollaTempAllocator>(static_cast<size_t>(temp_bytes));

        const uint32_t hw = SKOLLA_HAS_THREADS ? std::thread::hardware_concurrency() : 1u;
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
        sleep_listener.ids.resize(cfg.max_bodies);
        physics_system.SetBodyActivationListener(&sleep_listener);
        if (cfg.collect_contact_stats) {
            physics_system.SetContactListener(&contact_listener);
        }
    }

    JPH::ShapeRefC shared_shape(const Collider& col) {
        const ShapeKey key = shape_key(col);
        if (const auto it = shapes.find(key); it != shapes.end()) {
            return it->second;
        }
        const JPH::ShapeRefC shape = create_shape(key);
        shapes.emplace(key, shape);
        // Procedurally sized colliders must not grow the cache without bound.
        if (shapes.size() >= shape_purge_size) {
            std::erase_if(shapes, [](const auto& kv) { return kv.second->GetRefCount() == 1u; });
            shape_purge_size = std::max(kMinShapePurgeSize, shapes.size() * 2u);
        }
        return shape;
    }
};

PhysicsWorld::PhysicsWorld(const PhysicsWorldConfig& config)
    : impl_(std::make_unique<Impl>(config)) {}

PhysicsWorld::~PhysicsWorld() = default;

uint32_t PhysicsWorld::sync_spawns(entt::registry& registry, entt::entity only) {
    auto view = registry.view<const RigidBody, const Collider, const WorldTransform,
                              const SpawnPendingTag>(entt::exclude<PhysicsBodyHandle>);
    // Collected first: spawning edits the tag storage the view iterates.
    std::vector<entt::entity>& pending = impl_->spawn_list;
    pending.clear();
    if (only == entt::null) {
        for (const entt::entity e : view) {
            pending.push_back(e);
        }
    } else if (view.contains(only)) {
        pending.push_back(only);
    }
    if (pending.empty()) {
        return 0u;
    }

    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    impl_->static_ids.clear();
    impl_->moving_ids.clear();
    impl_->static_ids.reserve(pending.size());
    impl_->moving_ids.reserve(pending.size());

    // Adding in one batch builds a far better broadphase tree than one by one.
    const auto add_batch = [&bi](std::vector<JPH::BodyID>& ids, JPH::EActivation activation) {
        if (ids.empty()) {
            return;
        }
        const int count = static_cast<int>(ids.size());
        const JPH::BodyInterface::AddState state = bi.AddBodiesPrepare(ids.data(), count);
        bi.AddBodiesFinalize(ids.data(), count, state, activation);
        ids.clear();
    };
    const auto add_created = [this, &add_batch] {
        add_batch(impl_->static_ids, JPH::EActivation::DontActivate);
        add_batch(impl_->moving_ids, JPH::EActivation::Activate);
    };

    uint32_t spawned = 0u;
    try {
        for (const entt::entity e : pending) {
            const auto& rb = registry.get<const RigidBody>(e);
            const auto& col = registry.get<const Collider>(e);
            const auto& world = registry.get<const WorldTransform>(e).trs;

            if (!math::is_finite(world) || !math::is_finite(rb.linear_velocity) ||
                !math::is_finite(rb.angular_velocity) || !math::is_finite(col.half_extents)) {
                SKOLLA_LOG_ERROR("physics: non-finite spawn state for entity %u; body not created",
                               static_cast<uint32_t>(entt::to_integral(e)));
                // An invalid handle stops the spawn being retried every step.
                registry.emplace<PhysicsBodyHandle>(e);
                registry.remove<SpawnPendingTag>(e);
                continue;
            }

            const bool is_static = rb.motion_type == BodyMotionType::Static;
            if (const entt::entity owner = compound_owner(registry, e); owner != entt::null) {
                registry.remove<CompoundPart>(e);
                registry.emplace<CompoundPart>(e, owner);
                registry.remove<SpawnPendingTag>(e);
                continue;
            }
            const JPH::ShapeRefC shape = impl_->shared_shape(col);
            JPH::BodyCreationSettings settings(shape, to_jph_rvec3(world.position),
                                               to_jph_quat(world.rotation),
                                               to_jph_motion(rb.motion_type),
                                               is_static ? layers::kNonMoving : layers::kMoving);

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

            const entt::entity carrier = rb.motion_type == BodyMotionType::Dynamic
                                             ? entt::entity{entt::null}
                                             : dynamic_ancestor(registry, e);
            const entt::entity owner = carrier != entt::null ? carrier : e;
            settings.mCollisionGroup.SetGroupID(group_id(owner));
            if (carrier != entt::null) {
                settings.mCollisionGroup.SetGroupFilter(impl_->carrier_filter);
            }

            if (rb.motion_type == BodyMotionType::Dynamic) {
                settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
                settings.mMassPropertiesOverride.mMass = body_mass(rb);
                settings.mAllowedDOFs = allowed_dofs(rb);

                if (rb.continuous_collision != 0u) {
                    settings.mMotionQuality = JPH::EMotionQuality::LinearCast;
                }
            }

            const JPH::Body* body = bi.CreateBody(settings);
            if (body == nullptr) {
                if (!impl_->capacity_warned) { // retried every step: log only once
                    SKOLLA_LOG_ERROR("physics: failed to create Jolt body for entity %u (max_bodies reached?)",
                                   static_cast<uint32_t>(entt::to_integral(e)));
                    impl_->capacity_warned = true;
                }
                continue;
            }
            impl_->capacity_warned = false;
            (is_static ? impl_->static_ids : impl_->moving_ids).push_back(body->GetID());

            PhysicsBodyHandle handle{};
            handle.body_id = body->GetID().GetIndexAndSequenceNumber();
            handle.motion_type = rb.motion_type;
            handle.synced_position = world.position;
            handle.synced_rotation = world.rotation;
            handle.collision_owner = owner;
            registry.emplace<PhysicsBodyHandle>(e, handle);
            if (is_static) {
                registry.emplace_or_replace<StaticBodyTag>(e);
            } else if (rb.motion_type == BodyMotionType::Kinematic) {
                registry.emplace_or_replace<KinematicBodyTag>(e);
            }
            if (carrier != entt::null) {
                registry.emplace_or_replace<CarriedBodyTag>(e);
            }

            // Dynamic and Kinematic bodies participate in fixed-step render
            // interpolation; initialize PrevWorldTransform to spawn pose so the
            // first frame never streaks from the origin.
            if (!is_static) {
                registry.emplace_or_replace<PrevWorldTransform>(e, world);
            }
            if (rb.motion_type == BodyMotionType::Dynamic && hierarchy::has_children(registry, e)) {
                registry.emplace_or_replace<CompoundRebuildTag>(e); // may own parts already
            }
            registry.remove<SpawnPendingTag>(e);

            ++spawned;
            ++impl_->added_since_optimize;
        }
    } catch (...) {
        add_created(); // bodies that already have a handle must be in the world
        throw;
    }
    add_created();
    return spawned;
}

void PhysicsWorld::refresh_composition(entt::registry& registry) {
    // 1) Parts whose owner changed. Collected first: the loops edit storages.
    std::vector<entt::entity>& changed = impl_->spawn_list;
    changed.clear();
    auto parts = registry.view<const CompoundPart>();
    for (const entt::entity e : parts) {
        if (compound_owner(registry, e) != parts.get<const CompoundPart>(e).owner) {
            changed.push_back(e);
        }
    }
    for (const entt::entity e : changed) {
        const entt::entity owner = compound_owner(registry, e);
        registry.remove<CompoundPart>(e);
        if (owner != entt::null) {
            registry.emplace<CompoundPart>(e, owner);
        } else {
            registry.emplace_or_replace<SpawnPendingTag>(e); // a body of its own again
        }
    }

    // 2) Static bodies that are now below a Dynamic one become parts.
    changed.clear();
    auto statics = registry.view<const PhysicsBodyHandle, const StaticBodyTag>();
    for (const entt::entity e : statics) {
        if (compound_owner(registry, e) != entt::null) {
            changed.push_back(e);
        }
    }
    for (const entt::entity e : changed) {
        registry.remove<PhysicsBodyHandle, StaticBodyTag, CarriedBodyTag, TeleportPendingTag>(e);
        registry.emplace<CompoundPart>(e, compound_owner(registry, e));
    }

    // 3) The remaining non-Dynamic bodies: who carries them?
    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    auto view = registry.view<const RigidBody, PhysicsBodyHandle>();
    for (const entt::entity e : view) {
        auto& handle = view.get<PhysicsBodyHandle>(e);
        if (handle.body_id == PhysicsBodyHandle::kInvalidBodyId ||
            handle.motion_type == BodyMotionType::Dynamic) {
            continue;
        }
        const entt::entity carrier = dynamic_ancestor(registry, e);
        if (carrier != entt::null) {
            registry.emplace_or_replace<CarriedBodyTag>(e);
        } else {
            registry.remove<CarriedBodyTag>(e);
        }
        const entt::entity owner = carrier != entt::null ? carrier : e;
        if (owner == handle.collision_owner) {
            continue;
        }
        handle.collision_owner = owner;

        JPH::CollisionGroup group;
        group.SetGroupID(group_id(owner));
        if (carrier != entt::null) {
            group.SetGroupFilter(impl_->carrier_filter);
        }
        const JPH::BodyID id(handle.body_id);
        bi.SetCollisionGroup(id, group);
        bi.InvalidateContactCache(id);
        wake_around(bi, id);
    }
}

void PhysicsWorld::update_compounds(entt::registry& registry, bool parts_may_have_moved) {
    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    const JPH::BodyLockInterfaceNoLock& bodies = impl_->physics_system.GetBodyLockInterfaceNoLock();

    const auto body_id_of = [&registry](entt::entity e) {
        const auto* handle = registry.try_get<PhysicsBodyHandle>(e);
        return JPH::BodyID(handle != nullptr ? handle->body_id : PhysicsBodyHandle::kInvalidBodyId);
    };
    // Mass stays RigidBody::mass; inertia and center of mass follow the shape.
    const auto apply_mass = [&](entt::entity owner, const JPH::BodyID& id) {
        JPH::Body* body = bodies.TryGetBody(id);
        if (body == nullptr) {
            return;
        }
        const auto& rb = registry.get<const RigidBody>(owner);
        JPH::MassProperties mass = body->GetShape()->GetMassProperties();
        mass.ScaleToMass(body_mass(rb));
        mass.mInertia(3, 3) = 1.0f;
        body->GetMotionProperties()->SetMassProperties(allowed_dofs(rb), mass);
    };

    if (parts_may_have_moved) {
        auto parts = registry.view<CompoundPart, const LocalTransform>();
        for (const entt::entity e : parts) {
            auto& part = parts.get<CompoundPart>(e);
            const entt::entity owner = part.owner;
            if (!registry.valid(owner) || registry.all_of<CompoundRebuildTag>(owner)) {
                continue;
            }
            const math::TRS pose = part_pose(registry, e, owner, impl_->chain);
            if ((math::same_bits(pose.position, part.position) &&
                 math::same_bits(pose.rotation, part.rotation)) ||
                !math::is_finite(pose)) {
                continue;
            }
            const JPH::BodyID id = body_id_of(owner);
            const JPH::Body* body = id.IsInvalid() ? nullptr : bodies.TryGetBody(id);
            if (body == nullptr ||
                body->GetShape()->GetSubType() != JPH::EShapeSubType::MutableCompound) {
                continue; // the owner has no body yet
            }
            auto* shape = static_cast<JPH::MutableCompoundShape*>(
                const_cast<JPH::Shape*>(body->GetShape()));
            if (part.index >= shape->GetNumSubShapes() ||
                shape->GetCompoundUserData(part.index) !=
                    static_cast<uint32_t>(entt::to_integral(e))) {
                registry.emplace_or_replace<CompoundRebuildTag>(owner);
                continue;
            }
            part.position = pose.position;
            part.rotation = pose.rotation;
            if (!registry.all_of<CompoundMovedTag>(owner)) {
                wake_around(bi, id); // whatever rested on the part at its old place
                registry.emplace<CompoundMovedTag>(owner);
            }
            shape->ModifyShape(part.index, to_jph_vec3(pose.position), to_jph_quat(pose.rotation));
        }
    }

    std::vector<entt::entity>& owners = impl_->owner_list;

    owners.clear();
    for (const entt::entity e : registry.view<const CompoundMovedTag>()) {
        owners.push_back(e);
    }
    for (const entt::entity owner : owners) {
        const JPH::BodyID id = body_id_of(owner);
        const JPH::Body* body = id.IsInvalid() ? nullptr : bodies.TryGetBody(id);
        if (body != nullptr && !registry.all_of<CompoundRebuildTag>(owner)) {
            auto* shape = static_cast<JPH::MutableCompoundShape*>(
                const_cast<JPH::Shape*>(body->GetShape()));
            const JPH::Vec3 previous_com = shape->GetCenterOfMass();
            shape->AdjustCenterOfMass();
            bi.NotifyShapeChanged(id, previous_com, false, JPH::EActivation::Activate);
            apply_mass(owner, id);
            wake_around(bi, id);
        }
    }
    registry.clear<CompoundMovedTag>();

    owners.clear();
    for (const entt::entity e : registry.view<const CompoundRebuildTag>()) {
        owners.push_back(e);
    }
    for (const entt::entity owner : owners) {
        const JPH::BodyID id = body_id_of(owner);
        if (id.IsInvalid()) {
            continue; // stays tagged until the body exists
        }
        registry.remove<CompoundRebuildTag>(owner);
        const auto* rb = registry.try_get<const RigidBody>(owner);
        const auto* col = registry.try_get<const Collider>(owner);
        if (rb == nullptr || col == nullptr || rb->motion_type != BodyMotionType::Dynamic) {
            continue;
        }

        const JPH::ShapeRefC own_shape = impl_->shared_shape(*col);
        JPH::MutableCompoundShapeSettings settings;
        impl_->subtree.clear();
        hierarchy::collect_subtree(registry, owner, impl_->subtree);
        uint32_t count = 0u;
        for (const entt::entity e : impl_->subtree) {
            auto* part = registry.try_get<CompoundPart>(e);
            if (part == nullptr || part->owner != owner) {
                continue;
            }
            const math::TRS pose = part_pose(registry, e, owner, impl_->chain);
            const auto& part_col = registry.get<const Collider>(e);
            if (!math::is_finite(pose) || !math::is_finite(part_col.half_extents)) {
                SKOLLA_LOG_ERROR("physics: non-finite collider on entity %u left out of its body",
                               static_cast<uint32_t>(entt::to_integral(e)));
                part->index = 0u;
                continue;
            }
            if (!impl_->material_warned && (part_col.friction != col->friction ||
                                            part_col.restitution != col->restitution)) {
                SKOLLA_LOG_WARN("physics: entity %u: friction and restitution of a child collider "
                              "are ignored, its Dynamic parent's apply",
                              static_cast<uint32_t>(entt::to_integral(e)));
                impl_->material_warned = true;
            }
            if (count == 0u) {
                settings.AddShape(JPH::Vec3::sZero(), JPH::Quat::sIdentity(), own_shape,
                                  static_cast<uint32_t>(entt::to_integral(owner)));
            }
            part->position = pose.position;
            part->rotation = pose.rotation;
            part->index = ++count;
            settings.AddShape(to_jph_vec3(pose.position), to_jph_quat(pose.rotation),
                              impl_->shared_shape(part_col),
                              static_cast<uint32_t>(entt::to_integral(e)));
        }

        JPH::ShapeRefC shape = own_shape;
        if (count > 0u) {
            const JPH::ShapeSettings::ShapeResult result = settings.Create();
            if (result.HasError()) {
                SKOLLA_LOG_ERROR("physics: compound shape of entity %u failed: %s",
                               static_cast<uint32_t>(entt::to_integral(owner)),
                               result.GetError().c_str());
                continue;
            }
            shape = result.Get();
        }
        wake_around(bi, id);
        bi.SetShape(id, shape, false, JPH::EActivation::Activate);
        apply_mass(owner, id);
        wake_around(bi, id);
    }
}

void PhysicsWorld::apply_pose_changes(entt::registry& registry, bool all_static) {
    const auto apply = [this, &registry](entt::entity e, PhysicsBodyHandle& handle,
                                         const math::TRS& world) {
        handle.needs_teleport = false;
        handle.synced_position = world.position;
        handle.synced_rotation = world.rotation;
        if (!math::is_finite(world)) {
            SKOLLA_LOG_WARN("physics: ignored non-finite transform on entity %u",
                          static_cast<uint32_t>(entt::to_integral(e)));
            return;
        }
        set_body_transform(handle.body_id, world.position, world.rotation);
        if (auto* prev = registry.try_get<PrevWorldTransform>(e)) {
            prev->trs = world;
        }
    };

    auto teleports = registry.view<PhysicsBodyHandle, const WorldTransform, TeleportPendingTag>();
    for (const entt::entity e : teleports) {
        auto& handle = teleports.get<PhysicsBodyHandle>(e);
        if (handle.body_id != PhysicsBodyHandle::kInvalidBodyId && handle.needs_teleport) {
            apply(e, handle, teleports.get<const WorldTransform>(e).trs);
        }
    }
    registry.clear<TeleportPendingTag>();

    const auto apply_moved = [&apply](auto&& view) {
        for (const entt::entity e : view) {
            auto& handle = view.template get<PhysicsBodyHandle>(e);
            const auto& world = view.template get<const WorldTransform>(e).trs;
            if (handle.body_id == PhysicsBodyHandle::kInvalidBodyId ||
                (math::same_bits(world.position, handle.synced_position) &&
                 math::same_bits(world.rotation, handle.synced_rotation))) {
                continue;
            }
            apply(e, handle, world);
        }
    };
    if (all_static) {
        apply_moved(registry.view<PhysicsBodyHandle, const WorldTransform, StaticBodyTag>());
    } else {
        apply_moved(registry.view<PhysicsBodyHandle, const WorldTransform, StaticBodyTag,
                                  CarriedBodyTag>());
    }
}

void PhysicsWorld::track_kinematic_motion(entt::registry& registry, bool inside_fixed_tick) const {
    auto view = registry.view<PhysicsBodyHandle, const WorldTransform, KinematicBodyTag>();
    for (const entt::entity e : view) {
        auto& handle = view.get<PhysicsBodyHandle>(e);
        const auto& world = view.get<const WorldTransform>(e).trs;
        if (math::same_bits(world.position, handle.synced_position) &&
            math::same_bits(world.rotation, handle.synced_rotation)) {
            continue;
        }
        // A carried body moves with the simulation, not with the frame rate.
        handle.frame_driven = !inside_fixed_tick && !registry.all_of<CarriedBodyTag>(e);
        handle.synced_position = world.position;
        handle.synced_rotation = world.rotation;
    }
}

void PhysicsWorld::sync_from_ecs(entt::registry& registry, float fixed_dt, float frame_alpha) {
    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    auto view = registry.view<const PhysicsBodyHandle, const WorldTransform, KinematicBodyTag>();

    for (const entt::entity e : view) {
        const auto& handle = view.get<const PhysicsBodyHandle>(e);
        if (handle.body_id == PhysicsBodyHandle::kInvalidBodyId || !(fixed_dt > 0.0f)) {
            continue;
        }
        math::TRS target = view.get<const WorldTransform>(e).trs;
        if (!math::is_finite(target)) {
            continue;
        }
        const JPH::BodyID id(handle.body_id);
        if (handle.frame_driven && frame_alpha < 1.0f) {
            JPH::RVec3 pos;
            JPH::Quat rot;
            bi.GetPositionAndRotation(id, pos, rot);
            target.position = math::lerp(from_jph_rvec3(pos), target.position, frame_alpha);
            target.rotation = math::quat_nlerp(from_jph_quat(rot),
                                               math::quat_normalize(target.rotation), frame_alpha);
        }
        // MoveKinematic computes exact linear/angular velocity over fixed_dt
        // so resting dynamic bodies inherit friction from the body.
        bi.MoveKinematic(id, to_jph_rvec3(target.position), to_jph_quat(target.rotation), fixed_dt);
    }

    const uint32_t added = impl_->added_since_optimize;
    if (added >= kOptimizeBroadPhaseThreshold || (added > 0u && !impl_->optimized_once)) {
        impl_->physics_system.OptimizeBroadPhase();
        impl_->added_since_optimize = 0u;
        impl_->optimized_once = true;
    }
}

void PhysicsWorld::step(float fixed_dt) {
    impl_->sleep_listener.count.store(0u, std::memory_order_relaxed);
    const JPH::EPhysicsUpdateError err = impl_->physics_system.Update(
        fixed_dt, static_cast<int>(impl_->collision_steps),
        impl_->temp_allocator.get(), impl_->job_system.get());
    if (err != JPH::EPhysicsUpdateError::None) {
        if (impl_->capacity_errors % kCapacityWarningInterval == 0u) {
            SKOLLA_LOG_WARN("physics: out of contact space (Jolt error flags 0x%x): bodies will "
                          "interpenetrate. Raise max_body_pairs (%u) / max_contact_constraints (%u) "
                          "with the physics_limits scene directive",
                          static_cast<uint32_t>(err), impl_->max_body_pairs,
                          impl_->max_contact_constraints);
        }
        ++impl_->capacity_errors;
    }
}

void PhysicsWorld::sync_to_ecs(entt::registry& registry) {
    const JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();

    auto kinematic =
        registry.view<RigidBody, const PhysicsBodyHandle, const KinematicBodyTag>();
    for (const entt::entity e : kinematic) {
        const uint32_t raw_id = kinematic.get<const PhysicsBodyHandle>(e).body_id;
        if (raw_id == PhysicsBodyHandle::kInvalidBodyId) {
            continue;
        }
        const JPH::BodyID id(raw_id);
        auto& rb = kinematic.get<RigidBody>(e);
        rb.linear_velocity = from_jph_vec3(bi.GetLinearVelocity(id));
        rb.angular_velocity = from_jph_vec3(bi.GetAngularVelocity(id));
        registry.emplace_or_replace<MovedBodyTag>(e);
    }

    const JPH::BodyLockInterfaceNoLock& bodies = impl_->physics_system.GetBodyLockInterfaceNoLock();
    const auto read_back = [&registry, &bodies](const JPH::BodyID& id) {
        const JPH::Body* body = bodies.TryGetBody(id);
        if (body == nullptr || !body->IsDynamic()) {
            return;
        }
        const auto e = static_cast<entt::entity>(static_cast<entt::id_type>(body->GetUserData()));
        if (!registry.valid(e)) {
            return;
        }
        const auto [rb, world_c, local_c] =
            registry.try_get<RigidBody, WorldTransform, LocalTransform>(e);
        if (rb == nullptr || world_c == nullptr || local_c == nullptr) {
            return;
        }
        math::TRS& world = world_c->trs;
        world.position = from_jph_rvec3(body->GetPosition());
        world.rotation = from_jph_quat(body->GetRotation());
        rb->linear_velocity = from_jph_vec3(body->GetLinearVelocity());
        rb->angular_velocity = from_jph_vec3(body->GetAngularVelocity());

        // Roots: local == world. Children get their LocalTransform from
        // update_moved_body_subtrees(), once every parent pose is final (a
        // parent body may not have been read back yet at this point).
        const auto* hnode = registry.try_get<const HierarchyNode>(e);
        if (hnode == nullptr || hnode->parent == entt::null) {
            local_c->trs = world;
        }
        registry.emplace_or_replace<MovedBodyTag>(e);
    };

    // Only awake bodies can have moved, plus those that just fell asleep.
    const JPH::BodyID* active =
        impl_->physics_system.GetActiveBodiesUnsafe(JPH::EBodyType::RigidBody);
    const uint32_t active_count =
        impl_->physics_system.GetNumActiveBodies(JPH::EBodyType::RigidBody);
    for (uint32_t i = 0; i < active_count; ++i) {
        read_back(active[i]);
    }

    const SkollaSleepListener& sleep = impl_->sleep_listener;
    const size_t slept = sleep.count.load(std::memory_order_relaxed);
    if (slept <= sleep.ids.size()) {
        for (size_t i = 0; i < slept; ++i) {
            read_back(sleep.ids[i]);
        }
    } else { // overflow (bodies dozing off repeatedly in one step): read all
        JPH::BodyIDVector all;
        impl_->physics_system.GetBodies(all);
        for (const JPH::BodyID& id : all) {
            read_back(id);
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

void PhysicsWorld::set_angular_velocity(uint32_t body_id_raw, const math::Vec3& velocity) noexcept {
    if (body_id_raw == PhysicsBodyHandle::kInvalidBodyId || !impl_) {
        return;
    }
    JPH::BodyInterface& bi = impl_->physics_system.GetBodyInterfaceNoLock();
    const JPH::BodyID id(body_id_raw);
    bi.SetAngularVelocity(id, to_jph_vec3(velocity));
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
    s.capacity_errors = impl_->capacity_errors;
    return s;
}

} // namespace skolla::physics
