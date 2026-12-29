/**
 * @file ozz_validate.h
 * @brief Structural validation of a deserialized ozz animation.
 */

#ifndef SKOLLA_ENGINE_ANIMATION_OZZ_VALIDATE_H
#define SKOLLA_ENGINE_ANIMATION_OZZ_VALIDATE_H

namespace ozz::animation {
class Animation;
}

namespace skolla::animation {

/**
 * @brief Checks every invariant ozz's SamplingJob relies on without testing.
 *
 * ozz trusts its archives: corrupt key data makes sampling read out of bounds,
 * loop forever or produce NaN. An animation that passes is safe to sample at
 * any time, and everything ozz's AnimationBuilder emits passes.
 */
bool validate_animation_data(const ozz::animation::Animation& animation);

} // namespace skolla::animation

#endif /* SKOLLA_ENGINE_ANIMATION_OZZ_VALIDATE_H */
