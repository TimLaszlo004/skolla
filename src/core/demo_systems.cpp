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
} // namespace

void update_wave_system(entt::registry& registry, DemoState& state, float dt,
                         const std::vector<MetaInputEvent>& input_events) {
    state.time += static_cast<double>(dt);

    for (const MetaInputEvent& e : input_events) {
        if (e.device_type != META_INPUT_KEYBOARD) {
            continue;
        }
        if (e.action != META_INPUT_ACTION_PRESS && e.action != META_INPUT_ACTION_REPEAT) {
            continue;
        }
        switch (e.code) {
        case keys::kKeyW:
        case keys::kKeyUp:
            state.amplitude += 0.8f * dt;
            break;
        case keys::kKeyS:
        case keys::kKeyDown:
            state.amplitude -= 0.8f * dt;
            break;
        case keys::kKeyA:
        case keys::kKeyLeft:
            state.travel_speed -= 1.0f * dt;
            break;
        case keys::kKeyD:
        case keys::kKeyRight:
            state.travel_speed += 1.0f * dt;
            break;
        default:
            break;
        }
    }
    if (state.amplitude < 0.0f) {
        state.amplitude = 0.0f;
    }
    if (state.travel_speed < 0.0f) {
        state.travel_speed = 0.0f;
    }

    const float k = 0.55f;
    const float phase =
        static_cast<float>(std::fmod(state.time * static_cast<double>(state.travel_speed), kTwoPi));
    auto view = registry.view<const DemoWave, LocalTransform>();
    for (const entt::entity e : view) {
        const auto& wave = view.get<const DemoWave>(e);
        auto& local = view.get<LocalTransform>(e);
        const float s = std::sin(k * wave.base_position.x + 0.35f * wave.base_position.z - phase);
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
