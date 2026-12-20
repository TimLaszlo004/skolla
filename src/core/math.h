/**
 * @file math.h
 * @brief Minimal SIMD-friendly scalar math (vec3 + quaternion + TRS
 *        composition) used for hierarchy-to-world transform propagation.
 *
 * Deliberately dependency-free: Jolt (Phase 2) brings its own math types at
 * the physics boundary; this header only serves the ECS hierarchy flattening
 * hot path, so it stays tiny, branch-free where possible, and fully inline.
 */

#ifndef META_ENGINE_CORE_MATH_H
#define META_ENGINE_CORE_MATH_H

#include <cmath>

namespace meta::math {

/** @brief 3-component float vector. */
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

/**
 * @brief Unit quaternion stored as (x, y, z, w) - the same layout as the
 *        MetaRenderTransform C-ABI fields, so flattening is a plain copy.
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

/**
 * @brief Quaternion from a normalized axis and an angle in radians.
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
 * @brief Normalizes a quaternion; degenerate input falls back to identity so
 *        hierarchy propagation never produces NaNs.
 */
inline Quat quat_normalize(const Quat& q) {
    const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    if (n < 1e-12f) {
        return quat_identity();
    }
    const float inv = 1.0f / n;
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

/**
 * @brief Rotates vector v by unit quaternion q.
 *
 * Uses the branch-free form v + 2w*t + 2*cross(q.xyz, t) with t =
 * cross(q.xyz, v) instead of building a rotation matrix: hierarchy
 * propagation rotates each child offset exactly once, so a matrix would be
 * pure overhead.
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
 * @brief Translation-Rotation-Scale transform, the ECS-side local/world pose.
 *
 * Stored decomposed (not as a mat4) because hierarchy composition is cheap
 * and exact in TRS form, and the C-ABI wants pos/quat/scale triplets
 * directly - keeping mat4s would force a lossy decomposition at the
 * flatten step.
 */
struct TRS {
    Vec3 position{};
    Quat rotation{};
    Vec3 scale{1.0f, 1.0f, 1.0f};
};

/**
 * @brief Computes the world TRS of a child whose local TRS sits under a
 *        parent's world TRS: world = parent * local.
 *
 * - Scale composes component-wise (the standard TRS-tree approximation;
 *   shear from non-uniform parent scale under rotation is not representable
 *   in decomposed form and is intentionally dropped).
 * - Rotation is a Hamilton product (parent applied after/outside local),
 *   renormalized to fight drift in deep hierarchies.
 * - Position = parent.p + parent.r * (parent.s * local.p).
 */
inline TRS compose(const TRS& parent, const TRS& local) {
    TRS world;
    world.scale = cw_mul(parent.scale, local.scale);
    world.rotation = quat_normalize(quat_mul(parent.rotation, local.rotation));
    world.position = parent.position + quat_rotate(parent.rotation, cw_mul(parent.scale, local.position));
    return world;
}

} // namespace meta::math

#endif /* META_ENGINE_CORE_MATH_H */
