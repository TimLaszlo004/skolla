/**
 * @file ozz_validate.h
 * @brief Structural validation of a deserialized ozz animation.
 */

#ifndef META_ENGINE_ANIMATION_OZZ_VALIDATE_H
#define META_ENGINE_ANIMATION_OZZ_VALIDATE_H

namespace ozz::animation {
class Animation;
}

namespace meta::animation {

/**
 * @brief Checks every invariant ozz's SamplingJob relies on without testing.
 *
 * ozz trusts its archives: corrupt key data makes sampling read out of bounds,
 * loop forever or produce NaN. An animation that passes is safe to sample at
 * any time, and everything ozz's AnimationBuilder emits passes.
 */
bool validate_animation_data(const ozz::animation::Animation& animation);

} // namespace meta::animation

#endif /* META_ENGINE_ANIMATION_OZZ_VALIDATE_H */
