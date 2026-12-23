/**
 * @file demo_systems.cpp
 * @brief Phase 1 placeholder gameplay systems (wave field + orbits).
 */

#include "core/demo_systems.h"

#include <cmath>

#include "ecs/components.h"

namespace meta::demo {

namespace {
constexpr double kTwoPi = 6.28318530717958647692;
constexpr float  kTwoPiF = 6.2831853f;

constexpr uint32_t kBitRaise = 1u << 0;
constexpr uint32_t kBitLower = 1u << 1;
constexpr uint32_t kBitSlow  = 1u << 2;
constexpr uint32_t kBitFast  = 1u << 3;

uint32_t key_to_bit(uint32_t code) noexcept {
    switch (code) {
    case META_KEY_W:
    case META_KEY_UP:
        return kBitRaise;
    case META_KEY_S:
    case META_KEY_DOWN:
        return kBitLower;
    case META_KEY_A:
    case META_KEY_LEFT:
        return kBitSlow;
    case META_KEY_D:
    case META_KEY_RIGHT:
        return kBitFast;
    default:
        return 0u;
    }
}
} // namespace

void update_wave_system(entt::registry& registry, DemoState& state, float dt,
                         const std::vector<MetaInputEvent>& input_events) {
    state.time += static_cast<double>(dt);

    // Track key state from canonical PRESS / RELEASE edge events (and ensure
    // a quick press+release within the same frame still registers once).
    uint32_t pressed_this_frame = 0u;
    for (const MetaInputEvent& e : input_events) {
        if (e.device_type != META_INPUT_KEYBOARD) {
            continue;
        }
        const uint32_t bit = key_to_bit(e.code);
        if (bit == 0u) {
            continue;
        }
        if (e.action == META_INPUT_ACTION_PRESS || e.action == META_INPUT_ACTION_REPEAT) {
            state.held_mask |= bit;
            pressed_this_frame |= bit;
        } else if (e.action == META_INPUT_ACTION_RELEASE) {
            state.held_mask &= ~bit;
        }
    }

    const uint32_t active = state.held_mask | pressed_this_frame;
    if ((active & kBitRaise) != 0u) {
        state.amplitude += 0.8f * dt;
    }
    if ((active & kBitLower) != 0u) {
        state.amplitude -= 0.8f * dt;
    }
    if ((active & kBitSlow) != 0u) {
        state.travel_speed -= 1.0f * dt;
    }
    if ((active & kBitFast) != 0u) {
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

} // namespace meta::demo
