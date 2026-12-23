/**
 * @file demo_systems.h
 * @brief Phase 1 placeholder gameplay systems (wave field + orbits).
 *
 * Replaced in Phase 3 by .wasm gameplay modules driven by the batched
 * linear-memory runtime.
 */

#ifndef META_ENGINE_CORE_DEMO_SYSTEMS_H
#define META_ENGINE_CORE_DEMO_SYSTEMS_H

#include <cstdint>
#include <vector>

#include <entt/entt.hpp>

#include "meta_engine/meta_input_event.h"

namespace meta::demo {

/** @brief Demo key codes shared with the Unity demo host. */
namespace keys {
constexpr uint32_t kKeyW = 1;      /**< Raise wave amplitude. */
constexpr uint32_t kKeyS = 2;      /**< Lower wave amplitude. */
constexpr uint32_t kKeyA = 3;      /**< Slow wave travel. */
constexpr uint32_t kKeyD = 4;      /**< Speed up wave travel. */
constexpr uint32_t kKeyUp = 5;     /**< Alias of W. */
constexpr uint32_t kKeyDown = 6;   /**< Alias of S. */
constexpr uint32_t kKeyLeft = 7;   /**< Alias of A. */
constexpr uint32_t kKeyRight = 8;  /**< Alias of D. */
} // namespace keys

/** @brief Mutable wave field parameters (owned by MetaEngine). */
struct DemoState {
    float  amplitude = 1.2f;    /**< Peak wave height in world units. */
    float  travel_speed = 2.4f; /**< Wave propagation speed. */
    double time = 0.0;          /**< High-precision simulation clock (seconds). */
};

/** @brief Updates DemoWave entities and applies keyboard input events. */
void update_wave_system(entt::registry& registry, DemoState& state, float dt,
                        const std::vector<MetaInputEvent>& input_events);

/** @brief Advances DemoOrbit entities around their parent origin. */
void update_orbit_system(entt::registry& registry, float dt);

} // namespace meta::demo

#endif /* META_ENGINE_CORE_DEMO_SYSTEMS_H */
