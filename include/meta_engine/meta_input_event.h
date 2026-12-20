/**
 * @file meta_input_event.h
 * @brief Public POD layout of raw input events forwarded via
 *        meta_engine_push_input().
 *
 * The core lifecycle entry points in meta_engine_c_api.h take the event
 * buffer as `const void*` on purpose: this keeps the five core C-ABI symbols
 * stable while the input event format is allowed to evolve. This header
 * defines that format. It follows the same ABI rules as the core header:
 * POD, fixed-width types only, never std::string/std::vector.
 *
 * One-way data flow: the host converts its native input (Unity InputSystem,
 * Godot InputEvents, SDL) into this flat layout and pushes a whole frame's
 * events in a single batch. The engine never polls input back from the host.
 */

#ifndef META_INPUT_EVENT_H
#define META_INPUT_EVENT_H

#include <stdint.h>

#if defined(__cplusplus)
    #define META_IN_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
    #define META_IN_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
    #define META_IN_STATIC_ASSERT(cond, msg) typedef char meta_in_assertion_##__LINE__[(cond) ? 1 : -1]
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Which device an event originated from (MetaInputEvent::device_type). */
typedef enum MetaInputDeviceType {
    META_INPUT_KEYBOARD = 1, /**< Key events: `code` is a key/button code. */
    META_INPUT_MOUSE    = 2, /**< Mouse events: `code` is a button index; motion in analog_x/analog_y. */
    META_INPUT_GAMEPAD  = 3  /**< Gamepad events: `code` is an axis/button index. */
} MetaInputDeviceType;

/** @brief What happened to the key/button (MetaInputEvent::action). */
typedef enum MetaInputAction {
    META_INPUT_ACTION_RELEASE = 0, /**< Key/button released. */
    META_INPUT_ACTION_PRESS   = 1, /**< Key/button pressed. */
    META_INPUT_ACTION_REPEAT   = 2, /**< OS key repeat. */
    META_INPUT_ACTION_MOVE    = 3  /**< Pure motion (mouse move, axis change). */
} MetaInputAction;

/** @brief Keyboard modifier bitmask (MetaInputEvent::modifiers). */
typedef enum MetaInputModifier {
    META_MOD_SHIFT    = 1u << 0,
    META_MOD_CTRL     = 1u << 1,
    META_MOD_ALT      = 1u << 2,
    META_MOD_META     = 1u << 3,
    META_MOD_NUMLOCK  = 1u << 4
} MetaInputModifier;

/**
 * @brief One raw input event (32 bytes, 4-byte aligned).
 *
 * A frame's events are pushed as a contiguous array of these through
 * meta_engine_push_input(). `analog_x`/`analog_y` are overloaded by device:
 * mouse cursor position or movement delta, gamepad axis value in [-1, 1].
 * Unused fields are zero.
 */
typedef struct MetaInputEvent {
    uint32_t device_type;   /**< MetaInputDeviceType value. */
    uint32_t code;          /**< Key code / button index / axis index (host-defined namespace). */
    float    analog_x;      /**< Mouse X, gamepad axis X, or 0. */
    float    analog_y;      /**< Mouse Y, gamepad axis Y, or 0. */
    uint32_t action;        /**< MetaInputAction value. */
    uint32_t modifiers;     /**< Bitwise OR of MetaInputModifier values. */
    uint32_t padding0;      /**< Reserved, must be zero (keeps size a multiple of 8). */
    uint32_t padding1;      /**< Reserved, must be zero. */
} MetaInputEvent;

META_IN_STATIC_ASSERT(sizeof(MetaInputEvent) == 32,
    "MetaInputEvent must stay 32 bytes; changing it breaks host bindings");

#ifdef __cplusplus
}
#endif

#endif /* META_INPUT_EVENT_H */
