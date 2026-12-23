/**
 * @file demo_systems.h
 * @brief Phase 1 placeholder gameplay systems (wave field + orbits).
 *
 * Replaced in Phase 3 by .wasm gameplay modules driven by the batched
 * linear-memory runtime. Uses canonical MetaKeyCode values from
 * include/meta_engine/meta_input_event.h.
 */

#ifndef META_ENGINE_CORE_DEMO_SYSTEMS_H
#define META_ENGINE_CORE_DEMO_SYSTEMS_H

#include <cstdint>
#include <vector>

#include <entt/entt.hpp>

#include "meta_engine/meta_input_event.h"

namespace meta::demo {

/** @brief Mutable wave field parameters (owned by MetaEngine). */
struct DemoState {
    float    amplitude = 1.2f;    /**< Peak wave height in world units. */
    float    travel_speed = 2.4f; /**< Wave propagation speed (rad/s). */
    double   time = 0.0;          /**< High-precision simulation clock (seconds). */
    double   phase = 0.0;         /**< Integrated wave phase (rad, wrapped in [0, 2*pi)). */
    uint32_t held_mask = 0u;      /**< Bitmask of currently held wave control keys. */
};

/** @brief Updates DemoWave entities and applies canonical keyboard edge events. */
void update_wave_system(entt::registry& registry, DemoState& state, float dt,
                        const std::vector<MetaInputEvent>& input_events);

/** @brief Advances DemoOrbit entities around their parent origin. */
void update_orbit_system(entt::registry& registry, float dt);

} // namespace meta::demo

#endif /* META_ENGINE_CORE_DEMO_SYSTEMS_H */
