/**
 * @file ozz_validate.cpp
 * @brief Structural validation of a deserialized ozz animation (ozz 0.16.0,
 *        archive version 7). Revisit when the ozz version changes.
 */

#include "animation/ozz_validate.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include <ozz/animation/runtime/animation.h>
#include <ozz/base/encode/group_varint.h>
#include <ozz/base/span.h>

// The compressed key layouts are private to ozz.
#define OZZ_INCLUDE_PRIVATE_HEADER
#include "animation/runtime/animation_keyframe.h"

namespace skolla::animation {
namespace {

using ozz::animation::Animation;
using ozz::animation::internal::Float3Key;
using ozz::animation::internal::QuaternionKey;

/** @brief Key times of one channel, resolved through the timepoint table. */
struct KeyTimes {
    const float* timepoints;
    size_t       timepoint_count;
    const ozz::byte* ratios;
    bool         wide; // uint16 indices rather than uint8

    /** @return false if the index is out of range. */
    bool get(size_t key, float& out) const noexcept {
        size_t index = 0;
        if (wide) {
            uint16_t v = 0;
            std::memcpy(&v, ratios + key * 2u, sizeof(v));
            index = v;
        } else {
            index = static_cast<uint8_t>(ratios[key]);
        }
        if (index >= timepoint_count) {
            return false;
        }
        out = timepoints[index];
        return true;
    }
};

/**
 * @brief Checks the cache snapshot ("iframe") used to seek: it must equal the
 *        latest key of every track once all keys up to `last_key` are read.
 */
bool iframe_matches(const Animation::KeyframesCtrlConst& ctrl, size_t iframe,
                    const std::vector<uint32_t>& latest, std::vector<uint32_t>& decoded) {
    const size_t size = ctrl.iframe_entries.size();
    const size_t offset = ctrl.iframe_desc[iframe * 2u];
    // Group varint: one prefix byte, then four values of 1-4 bytes each.
    size_t position = offset;
    for (size_t group = 0; group < latest.size() / 4u; ++group) {
        if (position > size || size - position < 5u) {
            return false;
        }
        const auto prefix = static_cast<uint8_t>(ctrl.iframe_entries[position]);
        position += 1u;
        for (uint32_t i = 0; i < 4u; ++i) {
            position += ((prefix >> (i * 2u)) & 0x3u) + 1u;
        }
    }
    if (position > size) {
        return false;
    }
    decoded.resize(latest.size());
    ozz::DecodeGV4Stream(ctrl.iframe_entries.subspan(offset, size - offset),
                         ozz::make_span(decoded));
    return decoded == latest;
}

/**
 * @brief Validates one channel's key stream. `check_key(i, previous)` validates
 *        the value of key i and its continuity with its track's previous key
 *        (previous == i for a track's first key).
 */
template <typename CheckKey>
bool valid_channel(const Animation& animation, const Animation::KeyframesCtrlConst& ctrl,
                   size_t value_count, const CheckKey& check_key) {
    const auto timepoints = animation.timepoints();
    const size_t tracks = static_cast<size_t>(animation.num_soa_tracks()) * 4u;
    const size_t keys = ctrl.previouses.size();
    const bool wide = timepoints.size() > 255u;
    if (keys < tracks * 2u || value_count != keys ||
        ctrl.ratios.size() != keys * (wide ? 2u : 1u)) {
        return false;
    }
    const KeyTimes times{timepoints.begin(), timepoints.size(), ctrl.ratios.begin(), wide};

    const size_t iframes = ctrl.iframe_desc.size() / 2u;
    if (ctrl.iframe_desc.size() % 2u != 0u) {
        return false;
    }
    if (iframes > 0u) {
        // Seeking picks iframe int(0.5 + ratio / interval) for ratio in [0, 1].
        const float interval = ctrl.iframe_interval;
        if (!std::isfinite(interval) || !(interval > 0.0f) ||
            !(0.5f + 1.0f / interval < static_cast<float>(iframes) + 1.0f)) {
            return false;
        }
    }

    std::vector<uint32_t> latest(tracks);  // newest key of each track so far
    std::vector<uint32_t> track_of(keys);  // track of each key
    std::vector<uint32_t> decoded;
    size_t next_iframe = 0;
    float previous_order = 0.0f;
    for (size_t i = 0; i < keys; ++i) {
        const size_t back = ctrl.previouses[i];
        size_t previous = i;
        size_t track = i;
        if (i < tracks) { // first keys, one per track in order, at time 0
            float time = 0.0f;
            if (back != 0u || !times.get(i, time) || time != 0.0f) {
                return false;
            }
        } else {
            // Second keys follow in track order; later keys (which ozz can
            // rewind over) never point back into the first block.
            if (i < tracks * 2u ? back != tracks : (back == 0u || back > i - tracks)) {
                return false;
            }
            previous = i - back;
            track = track_of[previous];
            float time = 0.0f;
            float previous_time = 0.0f;
            // Keys are sorted by the time of the key they replace.
            if (latest[track] != previous || !times.get(i, time) ||
                !times.get(previous, previous_time) || !(time > previous_time) ||
                !(previous_time >= previous_order)) {
                return false;
            }
            previous_order = previous_time;
        }
        if (!check_key(i, previous)) {
            return false;
        }
        latest[track] = static_cast<uint32_t>(i);
        track_of[i] = static_cast<uint32_t>(track);

        if (next_iframe < iframes && ctrl.iframe_desc[next_iframe * 2u + 1u] == i) {
            if (i + 1u < tracks * 2u || !iframe_matches(ctrl, next_iframe, latest, decoded)) {
                return false;
            }
            ++next_iframe;
        }
    }
    if (next_iframe != iframes) {
        return false;
    }
    for (const uint32_t key : latest) { // every track ends at the clip's end
        float time = 0.0f;
        if (!times.get(key, time) || time != timepoints[timepoints.size() - 1u]) {
            return false;
        }
    }
    return true;
}

bool finite_half(uint16_t half) noexcept {
    return (half & 0x7C00u) != 0x7C00u;
}

/** @brief Decodes a smallest-three quaternion; false if it has no real 4th component. */
bool decode_quaternion(const QuaternionKey& key, float (&q)[4]) noexcept {
    int largest = 0;
    int sign = 0;
    int values[3];
    ozz::animation::internal::unpack(key, largest, sign, values);
    constexpr float kScale = 1.41421356237f / QuaternionKey::kfScale;
    constexpr float kOffset = -0.70710678118f;
    float sum = 0.0f;
    for (int i = 0, c = 0; i < 4; ++i) {
        if (i == largest) {
            continue;
        }
        q[i] = static_cast<float>(values[c++]) * kScale + kOffset;
        sum += q[i] * q[i];
    }
    // The three smallest components of a unit quaternion sum to at most 3/4.
    if (sum > 0.751f) {
        return false;
    }
    q[largest] = (sign != 0 ? -1.0f : 1.0f) * std::sqrt(1.0f - sum);
    return true;
}

} // namespace

bool validate_animation_data(const Animation& animation) {
    const auto timepoints = animation.timepoints();
    if (animation.num_tracks() <= 0 || timepoints.size() < 2u || timepoints.size() > 0xFFFFu ||
        timepoints[0] != 0.0f) {
        return false;
    }
    for (size_t i = 1; i < timepoints.size(); ++i) {
        if (!(timepoints[i] >= timepoints[i - 1u])) {
            return false;
        }
    }
    if (!(std::fabs(timepoints[timepoints.size() - 1u] - 1.0f) < 1e-4f)) {
        return false;
    }

    const auto translations = animation.translations_values();
    const auto scales = animation.scales_values();
    const auto rotations = animation.rotations_values();
    const auto finite = [](const auto& values) {
        return [&values](size_t i, size_t /*previous*/) {
            const Float3Key& key = values[i];
            return finite_half(key.values[0]) && finite_half(key.values[1]) &&
                   finite_half(key.values[2]);
        };
    };
    const auto rotation = [&rotations](size_t i, size_t previous) {
        float a[4];
        float b[4];
        if (!decode_quaternion(rotations[i], a) || !decode_quaternion(rotations[previous], b)) {
            return false;
        }
        // ozz interpolates neighbours directly: opposite signs would pass
        // through the zero quaternion.
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3] > -0.1f;
    };

    return valid_channel(animation, animation.translations_ctrl(), translations.size(),
                         finite(translations)) &&
           valid_channel(animation, animation.rotations_ctrl(), rotations.size(), rotation) &&
           valid_channel(animation, animation.scales_ctrl(), scales.size(), finite(scales));
}

} // namespace skolla::animation
