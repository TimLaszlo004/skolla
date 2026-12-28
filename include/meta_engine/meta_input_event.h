/**
 * @file meta_input_event.h
 * @brief Public POD layout of raw input events forwarded via
 *        meta_engine_push_input().
 *
 * The core C-ABI passes the event array as `const void*` alongside an
 * explicit `event_stride` checked against `sizeof(MetaInputEvent)` so ABI
 * drift fails fast instead of reading out-of-bounds memory.
 *
 * UI interplay:
 *  - The engine never swallows input because a UI is on screen. Every event
 *    reaches gameplay systems; `ui_flags` says what the UI did with it, and
 *    each system decides what to ignore (see MetaInputUIFlags).
 *
 * Evolution policy:
 *  - Reserved fields are consumed before growing the struct.
 *  - Host bindings and the native library ship together and validate
 *    `META_ENGINE_ABI_VERSION` at creation time.
 *  - Host engines act purely as thin translators from their native input
 *    stack (Unity InputSystem, Godot InputEvents, Unreal Enhanced Input)
 *    into this canonical schema.
 */

#ifndef META_INPUT_EVENT_H
#define META_INPUT_EVENT_H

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

/** @brief Which device an event originated from (MetaInputEvent::device_type). */
typedef enum MetaInputDeviceType {
    META_INPUT_KEYBOARD = 1, /**< Key press/release/repeat; `code` is canonical key code. */
    META_INPUT_MOUSE    = 2, /**< Mouse button/move/scroll; `code` is MetaMouseButton; pos/delta in analog_x/y. */
    META_INPUT_GAMEPAD  = 3, /**< Gamepad button/axis; `code` is MetaGamepadButton or MetaGamepadAxis. */
    META_INPUT_TOUCH    = 4, /**< Multi-touch; `device_instance_id` is finger id; screen px in analog_x/y. */
    META_INPUT_VR       = 5, /**< VR controller button/axis (6DOF poses use MetaPoseEvent). */
    META_INPUT_TEXT     = 6, /**< Committed UTF-32 Unicode codepoint in `code` (for UI text boxes / IME). */
    /**
     * The host's drawable size changed: analog_x = width, analog_y = height (pixels),
     * code = dp ratio * 1000 (0 = keep the current ratio). Sets the UI viewport,
     * overriding a scene's `ui_viewport`; send on startup and on every resize.
     */
    META_INPUT_VIEWPORT = 7
} MetaInputDeviceType;

/**
 * @brief Written by the engine into MetaInputEvent::ui_flags (hosts send 0).
 *
 * The gamepad reaches the UI only while a menu has focus (META_UI_NAV_FOCUS):
 * D-pad and left stick move it, A activates, B leaves a text field. Centred
 * stick values are never flagged, so a filtering game always sees them.
 *
 * A release carries the same flags as the press it ends (per key, mouse button
 * and touch finger), so ignoring events matching ANY mask never leaves a key or
 * button stuck. A game that wants the UI to block it ignores `ui_flags != 0`;
 * one that only cares about typing ignores META_INPUT_UI_TEXT; one that wants
 * everything ignores the field.
 */
typedef enum MetaInputUIFlags {
    /** Pointer/touch over visible or interactive UI, or a drag that started there. */
    META_INPUT_UI_POINTER = 1u << 0,
    /** Keyboard/text input used for typing into a focused text field. */
    META_INPUT_UI_TEXT    = 1u << 1,
    /** The UI acted on the event (activated a button, scrolled, moved focus, ...). */
    META_INPUT_UI_HANDLED = 1u << 2
} MetaInputUIFlags;

/** @brief MetaInputEvent::code for a mouse META_INPUT_ACTION_MOVE. */
typedef enum MetaMouseMotion {
    META_MOUSE_MOTION_ABSOLUTE = 0, /**< analog_x/y = cursor position in viewport pixels. */
    /** analog_x/y = raw delta (locked cursor, mouse-look); never reaches the UI. */
    META_MOUSE_MOTION_RELATIVE = 1
} MetaMouseMotion;

/** @brief What happened to the control (MetaInputEvent::action). */
typedef enum MetaInputAction {
    META_INPUT_ACTION_RELEASE = 0, /**< Key/button/touch released. */
    META_INPUT_ACTION_PRESS   = 1, /**< Key/button/touch pressed. */
    META_INPUT_ACTION_REPEAT  = 2, /**< OS key repeat. */
    META_INPUT_ACTION_MOVE    = 3, /**< Pointer/touch move or analog axis change. */
    /** Mouse wheel / trackpad scroll delta in analog_x/y; positive y scrolls content down. */
    META_INPUT_ACTION_SCROLL  = 4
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
 * @brief Canonical physical keyboard key codes (USB HID Usage Page 0x07
 *        aligned; MetaInputEvent::code for META_INPUT_KEYBOARD).
 *
 * Hosts translate their native key enums (Unity Key, Godot Key, SDL_Scancode,
 * Win32/X11) into these canonical values so gameplay systems behave identically
 * across every host engine and keyboard layout.
 */
typedef enum MetaKeyCode {
    META_KEY_UNKNOWN     = 0,
    META_KEY_A           = 4,
    META_KEY_B           = 5,
    META_KEY_C           = 6,
    META_KEY_D           = 7,
    META_KEY_E           = 8,
    META_KEY_F           = 9,
    META_KEY_G           = 10,
    META_KEY_H           = 11,
    META_KEY_I           = 12,
    META_KEY_J           = 13,
    META_KEY_K           = 14,
    META_KEY_L           = 15,
    META_KEY_M           = 16,
    META_KEY_N           = 17,
    META_KEY_O           = 18,
    META_KEY_P           = 19,
    META_KEY_Q           = 20,
    META_KEY_R           = 21,
    META_KEY_S           = 22,
    META_KEY_T           = 23,
    META_KEY_U           = 24,
    META_KEY_V           = 25,
    META_KEY_W           = 26,
    META_KEY_X           = 27,
    META_KEY_Y           = 28,
    META_KEY_Z           = 29,
    META_KEY_1           = 30,
    META_KEY_2           = 31,
    META_KEY_3           = 32,
    META_KEY_4           = 33,
    META_KEY_5           = 34,
    META_KEY_6           = 35,
    META_KEY_7           = 36,
    META_KEY_8           = 37,
    META_KEY_9           = 38,
    META_KEY_0           = 39,
    META_KEY_ENTER       = 40,
    META_KEY_ESCAPE      = 41,
    META_KEY_BACKSPACE   = 42,
    META_KEY_TAB         = 43,
    META_KEY_SPACE       = 44,
    META_KEY_F1          = 58,
    META_KEY_F2          = 59,
    META_KEY_F3          = 60,
    META_KEY_F4          = 61,
    META_KEY_F5          = 62,
    META_KEY_F6          = 63,
    META_KEY_F7          = 64,
    META_KEY_F8          = 65,
    META_KEY_F9          = 66,
    META_KEY_F10         = 67,
    META_KEY_F11         = 68,
    META_KEY_F12         = 69,
    META_KEY_INSERT      = 73,
    META_KEY_HOME        = 74,
    META_KEY_PAGE_UP     = 75,
    META_KEY_DELETE      = 76,
    META_KEY_END         = 77,
    META_KEY_PAGE_DOWN   = 78,
    META_KEY_RIGHT       = 79,
    META_KEY_LEFT        = 80,
    META_KEY_DOWN        = 81,
    META_KEY_UP          = 82,
    META_KEY_KP_ENTER    = 88,
    META_KEY_LEFT_CTRL   = 224,
    META_KEY_LEFT_SHIFT  = 225,
    META_KEY_LEFT_ALT    = 226,
    META_KEY_LEFT_META   = 227,
    META_KEY_RIGHT_CTRL  = 228,
    META_KEY_RIGHT_SHIFT = 229,
    META_KEY_RIGHT_ALT   = 230,
    META_KEY_RIGHT_META  = 231
} MetaKeyCode;

/** @brief Canonical mouse buttons (MetaInputEvent::code for META_INPUT_MOUSE). */
typedef enum MetaMouseButton {
    META_MOUSE_PRIMARY   = 0, /**< Left button. */
    META_MOUSE_SECONDARY = 1, /**< Right button. */
    META_MOUSE_MIDDLE    = 2, /**< Middle / wheel button. */
    META_MOUSE_BACK      = 3, /**< Side button 1 (X1). */
    META_MOUSE_FORWARD   = 4  /**< Side button 2 (X2). */
} MetaMouseButton;

/**
 * @brief Canonical W3C-Gamepad-aligned buttons (MetaInputEvent::code for
 *        META_INPUT_GAMEPAD when action is PRESS/RELEASE).
 */
typedef enum MetaGamepadButton {
    META_GP_SOUTH          = 0,  /**< A / Cross. */
    META_GP_EAST           = 1,  /**< B / Circle. */
    META_GP_WEST           = 2,  /**< X / Square. */
    META_GP_NORTH          = 3,  /**< Y / Triangle. */
    META_GP_LEFT_SHOULDER  = 4,  /**< L1 / LB. */
    META_GP_RIGHT_SHOULDER = 5,  /**< R1 / RB. */
    META_GP_LEFT_TRIGGER   = 6,  /**< L2 / LT (digital). */
    META_GP_RIGHT_TRIGGER  = 7,  /**< R2 / RT (digital). */
    META_GP_SELECT         = 8,  /**< Back / View / Share. */
    META_GP_START          = 9,  /**< Start / Menu / Options. */
    META_GP_LEFT_STICK     = 10, /**< L3. */
    META_GP_RIGHT_STICK    = 11, /**< R3. */
    META_GP_DPAD_UP        = 12,
    META_GP_DPAD_DOWN      = 13,
    META_GP_DPAD_LEFT      = 14,
    META_GP_DPAD_RIGHT     = 15,
    META_GP_GUIDE          = 16  /**< Home / Xbox / PS button. */
} MetaGamepadButton;

/**
 * @brief Canonical gamepad axes (MetaInputEvent::code for META_INPUT_GAMEPAD
 *        when action is META_INPUT_ACTION_MOVE; host supplies raw normalized
 *        values in [-1, 1] or [0, 1] for triggers - deadzones/curves are
 *        applied inside the Meta-Engine for cross-host determinism).
 */
typedef enum MetaGamepadAxis {
    META_GP_AXIS_LEFT_STICK    = 0, /**< analog_x = X [-1,1], analog_y = Y [-1,1] (up positive). */
    META_GP_AXIS_RIGHT_STICK   = 1, /**< analog_x = X [-1,1], analog_y = Y [-1,1] (up positive). */
    META_GP_AXIS_LEFT_TRIGGER  = 2, /**< analog_x = value [0,1], analog_y = 0. */
    META_GP_AXIS_RIGHT_TRIGGER = 3  /**< analog_x = value [0,1], analog_y = 0. */
} MetaGamepadAxis;

/** @brief Canonical VR controller buttons (MetaInputEvent::code for META_INPUT_VR). */
typedef enum MetaVRButton {
    META_VR_TRIGGER          = 0,
    META_VR_GRIP             = 1,
    META_VR_MENU             = 2,
    META_VR_PRIMARY          = 3, /**< A / X. */
    META_VR_SECONDARY        = 4, /**< B / Y. */
    META_VR_TRACKPAD_CLICK   = 5,
    META_VR_THUMBSTICK_CLICK = 6
} MetaVRButton;

/** @brief Canonical VR controller axes (MetaInputEvent::code for META_INPUT_VR MOVE). */
typedef enum MetaVRAxis {
    META_VR_AXIS_TRIGGER    = 0, /**< analog_x in [0,1]. */
    META_VR_AXIS_GRIP       = 1, /**< analog_x in [0,1]. */
    META_VR_AXIS_THUMBSTICK = 2, /**< analog_x/y in [-1,1]. */
    META_VR_AXIS_TRACKPAD   = 3  /**< analog_x/y in [-1,1]. */
} MetaVRAxis;

/**
 * @brief One raw input event (32 bytes, 16-byte aligned).
 *
 * A frame's events are pushed as a contiguous array through
 * meta_engine_push_input(engine, events, count, sizeof(MetaInputEvent)).
 * Unused fields must be zero.
 */
typedef struct META_ALIGNAS(16) MetaInputEvent {
    uint32_t device_type;        /**< MetaInputDeviceType value. */
    uint32_t code;               /**< Canonical key/button/axis code or UTF-32 codepoint. */
    float    analog_x;           /**< Mouse/touch X (viewport pixels, top-left origin), scroll X, or axis X. */
    float    analog_y;           /**< Mouse/touch Y, scroll Y, or normalized axis Y. */
    uint32_t action;             /**< MetaInputAction value. */
    uint32_t modifiers;          /**< Bitwise OR of MetaInputModifier values. */
    uint32_t device_instance_id; /**< Gamepad index, VR controller id, or touch finger id. */
    uint32_t ui_flags;           /**< Set by the engine: MetaInputUIFlags. Hosts send 0. */
} MetaInputEvent;

META_STATIC_ASSERT(sizeof(MetaInputEvent) == 32,
    "MetaInputEvent must stay 32 bytes; changing it breaks host bindings");
META_STATIC_ASSERT(META_ALIGNOF(MetaInputEvent) == 16,
    "MetaInputEvent must stay 16-byte aligned");

#ifdef __cplusplus
}
#endif

#endif /* META_INPUT_EVENT_H */
