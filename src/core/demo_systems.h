/**
 * @file demo_systems.h
 * @brief Phase 1 placeholder gameplay systems (wave field + orbits).
 *
 * ARCHITECTURAL ROLE: in the final engine these systems are .wasm modules
 * executed by the batched linear-memory runtime (Phase 3): a system
 * declares its component slices, the engine memcpys those slices into WASM
 * linear memory, calls wasm_system_update(dt, entity_count) exactly once,
 * and reads back the mutated components in bulk. Until that runtime exists,
 * these C++ systems stand in for the demo so the host-side integration
 * (Unity binding, instanced rendering, input forwarding) can be built and
 * validated against the real C-ABI today.
 *
 * Key codes: MetaInputEvent::code is a host-defined namespace
 * (documented in meta_input_event.h). The Unity demo binding and these
 * systems share the constants below.
 */

#ifndef META_ENGINE_CORE_DEMO_SYSTEMS_H
#define META_ENGINE_CORE_DEMO_SYSTEMS_H

#include <cstdint>
#include <vector>

#include <entt/entt.hpp>

#include "meta_engine/meta_input_event.h"

namespace meta::demo {

/** @brief Host-defined key codes shared with the Unity C# binding. */
namespace keys {
constexpr uint32_t kKeyW = 1;      /**< Raise wave amplitude. */
constexpr uint32_t kKeyS = 2;      /**< Lower wave amplitude. */
constexpr uint32_t kKeyA = 3;      /**< Slow wave travel. */
constexpr uint32_t kKeyD = 4;      /**< Speed up wave travel. */
constexpr uint32_t kKeyUp = 5;     /**< Alias of W. */
constexpr uint32_t kKeyDown = 6;  /**< Alias of S. */
constexpr uint32_t kKeyLeft = 7;   /**< Alias of A. */
constexpr uint32_t kKeyRight = 8;  /**< Alias of D. */
} // namespace keys

/**
 * @brief Mutable parameters of the wave field (owned by MetaEngine, exposed
 *        for tests).
 */
struct DemoState {
    float amplitude = 1.2f;    /**< Peak wave height in world units. */
    float travel_speed = 2.4f; /**< How fast the field travels along x/z. */
    float time = 0.0f;        /**< Simulation time (advanced by dt). */
};

/**
 * @brief Animates every DemoWave entity's local Y from a travelling sine
 *        field and applies input-driven amplitude/speed changes.
 *
 * Bulk component update - the same access pattern the Phase 3 batch
 * copy will use: one pass over the tagged set, no per-entity callbacks.
 *
 * @note Thread-safety: simulation thread only (called from step()).
 */
void update_wave_system(entt::registry& registry, DemoState& state, float dt,
                        const std::vector<MetaInputEvent>& input_events);

/**
 * @brief Advances every DemoOrbit entity's angle and rewrites its local
 *        position on its orbit circle around the parent's origin.
 *
 * The engine's hierarchy propagation then composes the final world
 * transform (planet->moon chains nest naturally).
 *
 * @note Thread-safety: simulation thread only (called from step()).
 */
void update_orbit_system(entt::registry& registry, float dt);

} // namespace meta::demo

#endif /* META_ENGINE_CORE_DEMO_SYSTEMS_H */
