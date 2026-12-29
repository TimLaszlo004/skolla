/**
 * @file demo_systems.cpp
 * @brief Phase 1 placeholder gameplay systems (wave field + orbits).
 */

#include "core/demo_systems.h"

#include <cmath>

#include "ecs/components.h"

namespace skolla::demo {

namespace {
constexpr double kTwoPi = 6.28318530717958647692;
constexpr float  kTwoPiF = 6.2831853f;

// One bit per physical key, so releasing Up does not cancel a still-held W.
constexpr uint32_t kRaiseKeys = 0x03u; // W, Up
constexpr uint32_t kLowerKeys = 0x0Cu; // S, Down
constexpr uint32_t kSlowKeys  = 0x30u; // A, Left
constexpr uint32_t kFastKeys  = 0xC0u; // D, Right

uint32_t key_to_bit(uint32_t code) noexcept {
    switch (code) {
    case SKOLLA_KEY_W:     return 1u << 0;
    case SKOLLA_KEY_UP:    return 1u << 1;
    case SKOLLA_KEY_S:     return 1u << 2;
    case SKOLLA_KEY_DOWN:  return 1u << 3;
    case SKOLLA_KEY_A:     return 1u << 4;
    case SKOLLA_KEY_LEFT:  return 1u << 5;
    case SKOLLA_KEY_D:     return 1u << 6;
    case SKOLLA_KEY_RIGHT: return 1u << 7;
    default:             return 0u;
    }
}
} // namespace

void update_wave_system(entt::registry& registry, DemoState& state, float dt,
                         const std::vector<SkollaInputEvent>& input_events) {
    state.time += static_cast<double>(dt);

    // Track key state from canonical PRESS / RELEASE edge events (and ensure
    // a quick press+release within the same frame still registers once).
    uint32_t pressed_this_frame = 0u;
    for (const SkollaInputEvent& e : input_events) {
        // Ignore keys the UI used (typing, activating a button). Releases
        // carry their press's flags, so this never leaves a key held.
        if (e.device_type != SKOLLA_INPUT_KEYBOARD || e.ui_flags != 0u) {
            continue;
        }
        const uint32_t bit = key_to_bit(e.code);
        if (bit == 0u) {
            continue;
        }
        if (e.action == SKOLLA_INPUT_ACTION_PRESS || e.action == SKOLLA_INPUT_ACTION_REPEAT) {
            state.held_mask |= bit;
            pressed_this_frame |= bit;
        } else if (e.action == SKOLLA_INPUT_ACTION_RELEASE) {
            state.held_mask &= ~bit;
        }
    }

    const uint32_t active = state.held_mask | pressed_this_frame;
    if ((active & kRaiseKeys) != 0u) {
        state.amplitude += 0.8f * dt;
    }
    if ((active & kLowerKeys) != 0u) {
        state.amplitude -= 0.8f * dt;
    }
    if ((active & kSlowKeys) != 0u) {
        state.travel_speed -= 1.0f * dt;
    }
    if ((active & kFastKeys) != 0u) {
        state.travel_speed += 1.0f * dt;
    }

    if (state.amplitude < 0.0f) {
        state.amplitude = 0.0f;
    }
    if (state.travel_speed < 0.0f) {
        state.travel_speed = 0.0f;
    }

    // Integrate phase incrementally so speed changes remain continuous even
    // after hours of simulation uptime (never multiply total time by speed).
    state.phase = std::fmod(state.phase + static_cast<double>(state.travel_speed) *
                                              static_cast<double>(dt),
                            kTwoPi);

    const float k = 0.55f;
    const float phase_f = static_cast<float>(state.phase);
    auto view = registry.view<const DemoWave, LocalTransform>();
    for (const entt::entity e : view) {
        const auto& wave = view.get<const DemoWave>(e);
        auto& local = view.get<LocalTransform>(e);
        const float s = std::sin(k * wave.base_position.x + 0.35f * wave.base_position.z - phase_f);
        local.trs.position.y = wave.base_position.y + state.amplitude * s;
    }
}

void update_orbit_system(entt::registry& registry, float dt) {
    auto view = registry.view<DemoOrbit, LocalTransform>();
    for (const entt::entity e : view) {
        auto& orbit = view.get<DemoOrbit>(e);
        auto& local = view.get<LocalTransform>(e);
        orbit.angle = std::fmod(orbit.angle + orbit.speed * dt, kTwoPiF);
        local.trs.position.x = orbit.radius * std::cos(orbit.angle);
        local.trs.position.z = orbit.radius * std::sin(orbit.angle);
    }
}

} // namespace skolla::demo
