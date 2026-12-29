/**
 * @file math.h
 * @brief Minimal SIMD-friendly scalar math (vec3 + quaternion + TRS
 *        composition/interpolation) in Right-Handed Y-Up canonical space.
 *
 * Deliberately dependency-free: Jolt (Phase 2) brings its own math types at
 * the physics boundary; this header serves the ECS hierarchy flattening and
 * transform interpolation hot paths, staying tiny and fully inline.
 */

#ifndef SKOLLA_ENGINE_CORE_MATH_H
#define SKOLLA_ENGINE_CORE_MATH_H

#include <cmath>
#include <cstring>

namespace skolla::math {

/** @brief 3-component float vector (Right-Handed, Y-up, meters). */
struct Vec3 {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;

    constexpr Vec3() = default;
    constexpr Vec3(float ix, float iy, float iz) : x(ix), y(iy), z(iz) {}

    constexpr Vec3 operator+(const Vec3& o) const { return {x + o.x, y + o.y, z + o.z}; }
    constexpr Vec3 operator-(const Vec3& o) const { return {x - o.x, y - o.y, z - o.z}; }
    constexpr Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
};

/** @brief Component-wise product (used for scale composition). */
constexpr Vec3 cw_mul(const Vec3& a, const Vec3& b) { return {a.x * b.x, a.y * b.y, a.z * b.z}; }

/** @brief Linear interpolation between two Vec3 values. */
constexpr Vec3 lerp(const Vec3& a, const Vec3& b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
}

/**
 * @brief Unit quaternion stored as (x, y, z, w) - matches SkollaRenderTransform.
 */
struct Quat {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float w = 1.0f;

    constexpr Quat() = default;
    constexpr Quat(float ix, float iy, float iz, float iw) : x(ix), y(iy), z(iz), w(iw) {}
};

/** @brief Returns the identity quaternion (no rotation). */
constexpr Quat quat_identity() { return {0.0f, 0.0f, 0.0f, 1.0f}; }

/** @brief Conjugate (inverse for unit quaternions). */
constexpr Quat quat_conjugate(const Quat& q) { return {-q.x, -q.y, -q.z, q.w}; }

/**
 * @brief Quaternion from a normalized axis and an angle in radians (RH CCW).
 */
inline Quat quat_from_axis_angle(const Vec3& axis_normalized, float radians) {
    const float h = 0.5f * radians;
    const float s = std::sin(h);
    return {axis_normalized.x * s, axis_normalized.y * s, axis_normalized.z * s, std::cos(h)};
}

/**
 * @brief Hamilton product a * b (rotation a applied after b).
 */
constexpr Quat quat_mul(const Quat& a, const Quat& b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
    };
}

/**
 * @brief Normalizes a quaternion; degenerate, zero, or non-finite (NaN/Inf)
 *        input falls back to identity so hierarchy propagation never poisons
 *        child transforms.
 */
inline Quat quat_normalize(const Quat& q) {
    const float len_sq = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    // Negated comparison catches NaN as well as zero/subnormal inputs.
    if (!(len_sq > 1e-24f) || !std::isfinite(len_sq)) {
        return quat_identity();
    }
    const float inv = 1.0f / std::sqrt(len_sq);
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

/**
 * @brief Shortest-path normalized linear interpolation (used for fixed-step
 *        physics -> variable-Hz render interpolation).
 */
inline Quat quat_nlerp(const Quat& a, const Quat& b, float t) {
    const float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    const float sign = (dot < 0.0f) ? -1.0f : 1.0f;
    return quat_normalize(Quat{
        a.x + (sign * b.x - a.x) * t,
        a.y + (sign * b.y - a.y) * t,
        a.z + (sign * b.z - a.z) * t,
        a.w + (sign * b.w - a.w) * t,
    });
}

/**
 * @brief Rotates vector v by unit quaternion q using the branch-free form
 *        v + 2w*t + 2*cross(q.xyz, t) with t = cross(q.xyz, v).
 */
inline Vec3 quat_rotate(const Quat& q, const Vec3& v) {
    const Vec3 qv{q.x, q.y, q.z};
    const Vec3 t{
        qv.y * v.z - qv.z * v.y,
        qv.z * v.x - qv.x * v.z,
        qv.x * v.y - qv.y * v.x,
    };
    return {
        v.x + 2.0f * (q.w * t.x + (qv.y * t.z - qv.z * t.y)),
        v.y + 2.0f * (q.w * t.y + (qv.z * t.x - qv.x * t.z)),
        v.z + 2.0f * (q.w * t.z + (qv.x * t.y - qv.y * t.x)),
    };
}

/**
 * @brief Translation-Rotation-Scale transform (Right-Handed Y-Up).
 */
struct TRS {
    Vec3 position{};
    Quat rotation{};
    Vec3 scale{1.0f, 1.0f, 1.0f};
};

/**
 * @brief Computes world TRS of a child under a parent's world TRS:
 *        world = parent * local.
 */
inline TRS compose(const TRS& parent, const TRS& local) {
    TRS world;
    world.scale = cw_mul(parent.scale, local.scale);
    world.rotation = quat_normalize(quat_mul(parent.rotation, local.rotation));
    world.position = parent.position + quat_rotate(parent.rotation, cw_mul(parent.scale, local.position));
    return world;
}

/**
 * @brief Computes local TRS of a child given its parent's world TRS and desired
 *        world TRS: local = inverse(parent) * world.
 */
inline TRS inverse_compose(const TRS& parent, const TRS& world) {
    const Quat inv_rot = quat_conjugate(quat_normalize(parent.rotation));
    const Vec3 delta = quat_rotate(inv_rot, world.position - parent.position);
    auto safe_div = [](float num, float den) noexcept {
        return (std::fabs(den) > 1e-6f) ? (num / den) : 0.0f;
    };
    TRS local;
    local.position = {
        safe_div(delta.x, parent.scale.x),
        safe_div(delta.y, parent.scale.y),
        safe_div(delta.z, parent.scale.z),
    };
    local.rotation = quat_normalize(quat_mul(inv_rot, world.rotation));
    local.scale = {
        safe_div(world.scale.x, parent.scale.x),
        safe_div(world.scale.y, parent.scale.y),
        safe_div(world.scale.z, parent.scale.z),
    };
    return local;
}

/** @brief Bitwise equality, used to detect that a transform was rewritten. */
inline bool same_bits(const Vec3& a, const Vec3& b) { return std::memcmp(&a, &b, sizeof(Vec3)) == 0; }
inline bool same_bits(const Quat& a, const Quat& b) { return std::memcmp(&a, &b, sizeof(Quat)) == 0; }
inline bool same_bits(const TRS& a, const TRS& b) {
    return same_bits(a.position, b.position) && same_bits(a.rotation, b.rotation) &&
           same_bits(a.scale, b.scale);
}

/** @brief True if no component is NaN or infinite. */
inline bool is_finite(const Vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
inline bool is_finite(const Quat& q) {
    return std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z) && std::isfinite(q.w);
}
inline bool is_finite(const TRS& t) {
    return is_finite(t.position) && is_finite(t.rotation) && is_finite(t.scale);
}

/** @brief Interpolates two TRS transforms by alpha in [0, 1]. */
inline TRS trs_lerp(const TRS& a, const TRS& b, float alpha) {
    return TRS{
        lerp(a.position, b.position, alpha),
        quat_nlerp(a.rotation, b.rotation, alpha),
        lerp(a.scale, b.scale, alpha),
    };
}

} // namespace skolla::math

#endif /* SKOLLA_ENGINE_CORE_MATH_H */
