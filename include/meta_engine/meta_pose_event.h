/**
 * @file meta_pose_event.h
 * @brief Public POD layout of 6DOF spatial pose events (VR/XR/trackers)
 *        forwarded via meta_engine_push_poses().
 *
 * Kept separate from MetaInputEvent so high-frequency keyboard/mouse/gamepad
 * events stay 32 bytes while 6DOF poses carry position, orientation, and
 * tracking state in a dedicated 48-byte, 16-byte aligned channel.
 *
 * Coordinate System:
 *  - Positions and orientations must be converted by the host into the
 *    engine's canonical Right-Handed, Y-up meter space before pushing.
 *
 * XR Latency Note:
 *  - Head poses pushed here drive simulation gameplay, IK, and spatial audio.
 *  - Render-camera late-latching and XR frame reprojection MUST remain
 *    host-side so headset motion-to-photon latency stays minimal.
 */

#ifndef META_POSE_EVENT_H
#define META_POSE_EVENT_H

#include <stdint.h>

#ifndef META_ALIGNAS
    #if defined(__cplusplus)
        #define META_ALIGNAS(n) alignas(n)
        #define META_ALIGNOF(t) alignof(t)
        #define META_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
    #elif defined(_MSC_VER)
        #define META_ALIGNAS(n) __declspec(align(n))
        #define META_ALIGNOF(t) _Alignof(t)
        #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
            #define META_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
        #else
            #define META_STATIC_ASSERT(cond, msg) typedef char meta_static_assert_##__LINE__[(cond) ? 1 : -1]
        #endif
    #else
        #define META_ALIGNAS(n) __attribute__((aligned(n)))
        #define META_ALIGNOF(t) _Alignof(t)
        #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
            #define META_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
        #else
            #define META_STATIC_ASSERT(cond, msg) typedef char meta_static_assert_##__LINE__[(cond) ? 1 : -1]
        #endif
    #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Canonical tracked body/device slot (MetaPoseEvent::pose_slot). */
typedef enum MetaPoseSlot {
    META_POSE_HEAD       = 0, /**< HMD / viewer pose (gameplay/IK/audio only). */
    META_POSE_LEFT_HAND  = 1, /**< Left controller / hand pose. */
    META_POSE_RIGHT_HAND = 2, /**< Right controller / hand pose. */
    META_POSE_TRACKER    = 3  /**< Auxiliary full-body / puck tracker (distinguished by device_instance_id). */
} MetaPoseSlot;

/** @brief Tracking quality flags (MetaPoseEvent::flags). */
typedef enum MetaPoseFlags {
    META_POSE_TRACKED   = 1u << 0, /**< Pose is actively tracked. */
    META_POSE_ESTIMATED = 1u << 1, /**< Pose is extrapolated / dead-reckoned. */
    META_POSE_LOST      = 1u << 2  /**< Tracking lost; position/rotation may be stale. */
} MetaPoseFlags;

/**
 * @brief One 6DOF spatial pose sample (48 bytes, 16-byte aligned).
 */
typedef struct META_ALIGNAS(16) MetaPoseEvent {
    uint32_t device_instance_id; /**< Controller or tracker instance id. */
    uint32_t pose_slot;          /**< MetaPoseSlot value. */
    float    px, py, pz;         /**< Position in canonical RH Y-up meters. */
    float    qx, qy, qz, qw;     /**< Unit quaternion orientation (x, y, z, w). */
    uint32_t flags;              /**< Bitmask of MetaPoseFlags. */
    uint32_t reserved0;          /**< Reserved, must be 0. */
    uint32_t reserved1;          /**< Reserved, must be 0. */
} MetaPoseEvent;

META_STATIC_ASSERT(sizeof(MetaPoseEvent) == 48,
    "MetaPoseEvent must stay 48 bytes; changing it breaks host bindings");
META_STATIC_ASSERT(META_ALIGNOF(MetaPoseEvent) == 16,
    "MetaPoseEvent must stay 16-byte aligned");

#ifdef __cplusplus
}
#endif

#endif /* META_POSE_EVENT_H */
