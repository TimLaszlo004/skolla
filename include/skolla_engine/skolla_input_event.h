/**
 * @file skolla_input_event.h
 * @brief Public POD layout of raw input events forwarded via
 *        skolla_engine_push_input().
 *
 * The core C-ABI passes the event array as `const void*` alongside an
 * explicit `event_stride` checked against `sizeof(SkollaInputEvent)` so ABI
 * drift fails fast instead of reading out-of-bounds memory.
 *
 * UI interplay:
 *  - The engine never swallows input because a UI is on screen. Every event
 *    reaches gameplay systems; `ui_flags` says what the UI did with it, and
 *    each system decides what to ignore (see SkollaInputUIFlags).
 *
 * Evolution policy:
 *  - Reserved fields are consumed before growing the struct.
 *  - Host bindings and the native library ship together and validate
 *    `SKOLLA_ENGINE_ABI_VERSION` at creation time.
 *  - Host engines act purely as thin translators from their native input
 *    stack (Unity InputSystem, Godot InputEvents, Unreal Enhanced Input)
 *    into this canonical schema.
 */

#ifndef SKOLLA_INPUT_EVENT_H
#define SKOLLA_INPUT_EVENT_H

#include <stdint.h>

#ifndef SKOLLA_ALIGNAS
    #if defined(__cplusplus)
        #define SKOLLA_ALIGNAS(n) alignas(n)
        #define SKOLLA_ALIGNOF(t) alignof(t)
        #define SKOLLA_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
    #elif defined(_MSC_VER)
        #define SKOLLA_ALIGNAS(n) __declspec(align(n))
        #define SKOLLA_ALIGNOF(t) _Alignof(t)
        #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
            #define SKOLLA_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
        #else
            #define SKOLLA_STATIC_ASSERT(cond, msg) typedef char skolla_static_assert_##__LINE__[(cond) ? 1 : -1]
        #endif
    #else
        #define SKOLLA_ALIGNAS(n) __attribute__((aligned(n)))
        #define SKOLLA_ALIGNOF(t) _Alignof(t)
        #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
            #define SKOLLA_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
        #else
            #define SKOLLA_STATIC_ASSERT(cond, msg) typedef char skolla_static_assert_##__LINE__[(cond) ? 1 : -1]
        #endif
    #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Which device an event originated from (SkollaInputEvent::device_type). */
typedef enum SkollaInputDeviceType {
    SKOLLA_INPUT_KEYBOARD = 1, /**< Key press/release/repeat; `code` is canonical key code. */
    SKOLLA_INPUT_MOUSE    = 2, /**< Mouse button/move/scroll; `code` is SkollaMouseButton; pos/delta in analog_x/y. */
    SKOLLA_INPUT_GAMEPAD  = 3, /**< Gamepad button/axis; `code` is SkollaGamepadButton or SkollaGamepadAxis. */
    SKOLLA_INPUT_TOUCH    = 4, /**< Multi-touch; `device_instance_id` is finger id; screen px in analog_x/y. */
    SKOLLA_INPUT_VR       = 5, /**< VR controller button/axis (6DOF poses use SkollaPoseEvent). */
    SKOLLA_INPUT_TEXT     = 6, /**< Committed UTF-32 Unicode codepoint in `code` (for UI text boxes / IME). */
    /**
     * The host's drawable size changed: analog_x = width, analog_y = height (pixels),
     * code = dp ratio * 1000 (0 = keep the current ratio). Sets the UI viewport,
     * overriding a scene's `ui_viewport`; send on startup and on every resize.
     */
    SKOLLA_INPUT_VIEWPORT = 7
} SkollaInputDeviceType;

/**
 * @brief Written by the engine into SkollaInputEvent::ui_flags (hosts send 0).
 *
 * The gamepad reaches the UI only while a menu has focus (SKOLLA_UI_NAV_FOCUS):
 * D-pad and left stick move it, A activates, B leaves a text field. Centred
 * stick values are never flagged, so a filtering game always sees them.
 *
 * A release carries the same flags as the press it ends (per key, mouse button
 * and touch finger), so ignoring events matching ANY mask never leaves a key or
 * button stuck. A game that wants the UI to block it ignores `ui_flags != 0`;
 * one that only cares about typing ignores SKOLLA_INPUT_UI_TEXT; one that wants
 * everything ignores the field.
 */
typedef enum SkollaInputUIFlags {
    /** Pointer/touch over visible or interactive UI, or a drag that started there. */
    SKOLLA_INPUT_UI_POINTER = 1u << 0,
    /** Keyboard/text input used for typing into a focused text field. */
    SKOLLA_INPUT_UI_TEXT    = 1u << 1,
    /** The UI acted on the event (activated a button, scrolled, moved focus, ...). */
    SKOLLA_INPUT_UI_HANDLED = 1u << 2
} SkollaInputUIFlags;

/** @brief SkollaInputEvent::code for a mouse SKOLLA_INPUT_ACTION_MOVE. */
typedef enum SkollaMouseMotion {
    SKOLLA_MOUSE_MOTION_ABSOLUTE = 0, /**< analog_x/y = cursor position in viewport pixels. */
    /** analog_x/y = raw delta (locked cursor, mouse-look); never reaches the UI. */
    SKOLLA_MOUSE_MOTION_RELATIVE = 1
} SkollaMouseMotion;

/** @brief What happened to the control (SkollaInputEvent::action). */
typedef enum SkollaInputAction {
    SKOLLA_INPUT_ACTION_RELEASE = 0, /**< Key/button/touch released. */
    SKOLLA_INPUT_ACTION_PRESS   = 1, /**< Key/button/touch pressed. */
    SKOLLA_INPUT_ACTION_REPEAT  = 2, /**< OS key repeat. */
    SKOLLA_INPUT_ACTION_MOVE    = 3, /**< Pointer/touch move or analog axis change. */
    /** Mouse wheel / trackpad scroll delta in analog_x/y; positive y scrolls content down. */
    SKOLLA_INPUT_ACTION_SCROLL  = 4
} SkollaInputAction;

/** @brief Keyboard modifier bitmask (SkollaInputEvent::modifiers). */
typedef enum SkollaInputModifier {
    SKOLLA_MOD_SHIFT    = 1u << 0,
    SKOLLA_MOD_CTRL     = 1u << 1,
    SKOLLA_MOD_ALT      = 1u << 2,
    SKOLLA_MOD_META     = 1u << 3,
    SKOLLA_MOD_NUMLOCK  = 1u << 4
} SkollaInputModifier;

/**
 * @brief Canonical physical keyboard key codes (USB HID Usage Page 0x07
 *        aligned; SkollaInputEvent::code for SKOLLA_INPUT_KEYBOARD).
 *
 * Hosts translate their native key enums (Unity Key, Godot Key, SDL_Scancode,
 * Win32/X11) into these canonical values so gameplay systems behave identically
 * across every host engine and keyboard layout.
 */
typedef enum SkollaKeyCode {
    SKOLLA_KEY_UNKNOWN     = 0,
    SKOLLA_KEY_A           = 4,
    SKOLLA_KEY_B           = 5,
    SKOLLA_KEY_C           = 6,
    SKOLLA_KEY_D           = 7,
    SKOLLA_KEY_E           = 8,
    SKOLLA_KEY_F           = 9,
    SKOLLA_KEY_G           = 10,
    SKOLLA_KEY_H           = 11,
    SKOLLA_KEY_I           = 12,
    SKOLLA_KEY_J           = 13,
    SKOLLA_KEY_K           = 14,
    SKOLLA_KEY_L           = 15,
    SKOLLA_KEY_M           = 16,
    SKOLLA_KEY_N           = 17,
    SKOLLA_KEY_O           = 18,
    SKOLLA_KEY_P           = 19,
    SKOLLA_KEY_Q           = 20,
    SKOLLA_KEY_R           = 21,
    SKOLLA_KEY_S           = 22,
    SKOLLA_KEY_T           = 23,
    SKOLLA_KEY_U           = 24,
    SKOLLA_KEY_V           = 25,
    SKOLLA_KEY_W           = 26,
    SKOLLA_KEY_X           = 27,
    SKOLLA_KEY_Y           = 28,
    SKOLLA_KEY_Z           = 29,
    SKOLLA_KEY_1           = 30,
    SKOLLA_KEY_2           = 31,
    SKOLLA_KEY_3           = 32,
    SKOLLA_KEY_4           = 33,
    SKOLLA_KEY_5           = 34,
    SKOLLA_KEY_6           = 35,
    SKOLLA_KEY_7           = 36,
    SKOLLA_KEY_8           = 37,
    SKOLLA_KEY_9           = 38,
    SKOLLA_KEY_0           = 39,
    SKOLLA_KEY_ENTER       = 40,
    SKOLLA_KEY_ESCAPE      = 41,
    SKOLLA_KEY_BACKSPACE   = 42,
    SKOLLA_KEY_TAB         = 43,
    SKOLLA_KEY_SPACE       = 44,
    SKOLLA_KEY_F1          = 58,
    SKOLLA_KEY_F2          = 59,
    SKOLLA_KEY_F3          = 60,
    SKOLLA_KEY_F4          = 61,
    SKOLLA_KEY_F5          = 62,
    SKOLLA_KEY_F6          = 63,
    SKOLLA_KEY_F7          = 64,
    SKOLLA_KEY_F8          = 65,
    SKOLLA_KEY_F9          = 66,
    SKOLLA_KEY_F10         = 67,
    SKOLLA_KEY_F11         = 68,
    SKOLLA_KEY_F12         = 69,
    SKOLLA_KEY_INSERT      = 73,
    SKOLLA_KEY_HOME        = 74,
    SKOLLA_KEY_PAGE_UP     = 75,
    SKOLLA_KEY_DELETE      = 76,
    SKOLLA_KEY_END         = 77,
    SKOLLA_KEY_PAGE_DOWN   = 78,
    SKOLLA_KEY_RIGHT       = 79,
    SKOLLA_KEY_LEFT        = 80,
    SKOLLA_KEY_DOWN        = 81,
    SKOLLA_KEY_UP          = 82,
    SKOLLA_KEY_KP_ENTER    = 88,
    SKOLLA_KEY_LEFT_CTRL   = 224,
    SKOLLA_KEY_LEFT_SHIFT  = 225,
    SKOLLA_KEY_LEFT_ALT    = 226,
    SKOLLA_KEY_LEFT_META   = 227,
    SKOLLA_KEY_RIGHT_CTRL  = 228,
    SKOLLA_KEY_RIGHT_SHIFT = 229,
    SKOLLA_KEY_RIGHT_ALT   = 230,
    SKOLLA_KEY_RIGHT_META  = 231
} SkollaKeyCode;

/** @brief Canonical mouse buttons (SkollaInputEvent::code for SKOLLA_INPUT_MOUSE). */
typedef enum SkollaMouseButton {
    SKOLLA_MOUSE_PRIMARY   = 0, /**< Left button. */
    SKOLLA_MOUSE_SECONDARY = 1, /**< Right button. */
    SKOLLA_MOUSE_MIDDLE    = 2, /**< Middle / wheel button. */
    SKOLLA_MOUSE_BACK      = 3, /**< Side button 1 (X1). */
    SKOLLA_MOUSE_FORWARD   = 4  /**< Side button 2 (X2). */
} SkollaMouseButton;

/**
 * @brief Canonical W3C-Gamepad-aligned buttons (SkollaInputEvent::code for
 *        SKOLLA_INPUT_GAMEPAD when action is PRESS/RELEASE).
 */
typedef enum SkollaGamepadButton {
    SKOLLA_GP_SOUTH          = 0,  /**< A / Cross. */
    SKOLLA_GP_EAST           = 1,  /**< B / Circle. */
    SKOLLA_GP_WEST           = 2,  /**< X / Square. */
    SKOLLA_GP_NORTH          = 3,  /**< Y / Triangle. */
    SKOLLA_GP_LEFT_SHOULDER  = 4,  /**< L1 / LB. */
    SKOLLA_GP_RIGHT_SHOULDER = 5,  /**< R1 / RB. */
    SKOLLA_GP_LEFT_TRIGGER   = 6,  /**< L2 / LT (digital). */
    SKOLLA_GP_RIGHT_TRIGGER  = 7,  /**< R2 / RT (digital). */
    SKOLLA_GP_SELECT         = 8,  /**< Back / View / Share. */
    SKOLLA_GP_START          = 9,  /**< Start / Menu / Options. */
    SKOLLA_GP_LEFT_STICK     = 10, /**< L3. */
    SKOLLA_GP_RIGHT_STICK    = 11, /**< R3. */
    SKOLLA_GP_DPAD_UP        = 12,
    SKOLLA_GP_DPAD_DOWN      = 13,
    SKOLLA_GP_DPAD_LEFT      = 14,
    SKOLLA_GP_DPAD_RIGHT     = 15,
    SKOLLA_GP_GUIDE          = 16  /**< Home / Xbox / PS button. */
} SkollaGamepadButton;

/**
 * @brief Canonical gamepad axes (SkollaInputEvent::code for SKOLLA_INPUT_GAMEPAD
 *        when action is SKOLLA_INPUT_ACTION_MOVE; host supplies raw normalized
 *        values in [-1, 1] or [0, 1] for triggers - deadzones/curves are
 *        applied inside the Skolla for cross-host determinism).
 */
typedef enum SkollaGamepadAxis {
    SKOLLA_GP_AXIS_LEFT_STICK    = 0, /**< analog_x = X [-1,1], analog_y = Y [-1,1] (up positive). */
    SKOLLA_GP_AXIS_RIGHT_STICK   = 1, /**< analog_x = X [-1,1], analog_y = Y [-1,1] (up positive). */
    SKOLLA_GP_AXIS_LEFT_TRIGGER  = 2, /**< analog_x = value [0,1], analog_y = 0. */
    SKOLLA_GP_AXIS_RIGHT_TRIGGER = 3  /**< analog_x = value [0,1], analog_y = 0. */
} SkollaGamepadAxis;

/** @brief Canonical VR controller buttons (SkollaInputEvent::code for SKOLLA_INPUT_VR). */
typedef enum SkollaVRButton {
    SKOLLA_VR_TRIGGER          = 0,
    SKOLLA_VR_GRIP             = 1,
    SKOLLA_VR_MENU             = 2,
    SKOLLA_VR_PRIMARY          = 3, /**< A / X. */
    SKOLLA_VR_SECONDARY        = 4, /**< B / Y. */
    SKOLLA_VR_TRACKPAD_CLICK   = 5,
    SKOLLA_VR_THUMBSTICK_CLICK = 6
} SkollaVRButton;

/** @brief Canonical VR controller axes (SkollaInputEvent::code for SKOLLA_INPUT_VR MOVE). */
typedef enum SkollaVRAxis {
    SKOLLA_VR_AXIS_TRIGGER    = 0, /**< analog_x in [0,1]. */
    SKOLLA_VR_AXIS_GRIP       = 1, /**< analog_x in [0,1]. */
    SKOLLA_VR_AXIS_THUMBSTICK = 2, /**< analog_x/y in [-1,1]. */
    SKOLLA_VR_AXIS_TRACKPAD   = 3  /**< analog_x/y in [-1,1]. */
} SkollaVRAxis;

/**
 * @brief One raw input event (32 bytes, 16-byte aligned).
 *
 * A frame's events are pushed as a contiguous array through
 * skolla_engine_push_input(engine, events, count, sizeof(SkollaInputEvent)).
 * Unused fields must be zero.
 */
typedef struct SKOLLA_ALIGNAS(16) SkollaInputEvent {
    uint32_t device_type;        /**< SkollaInputDeviceType value. */
    uint32_t code;               /**< Canonical key/button/axis code or UTF-32 codepoint. */
    float    analog_x;           /**< Mouse/touch X (viewport pixels, top-left origin), scroll X, or axis X. */
    float    analog_y;           /**< Mouse/touch Y, scroll Y, or normalized axis Y. */
    uint32_t action;             /**< SkollaInputAction value. */
    uint32_t modifiers;          /**< Bitwise OR of SkollaInputModifier values. */
    uint32_t device_instance_id; /**< Gamepad index, VR controller id, or touch finger id. */
    uint32_t ui_flags;           /**< Set by the engine: SkollaInputUIFlags. Hosts send 0. */
} SkollaInputEvent;

SKOLLA_STATIC_ASSERT(sizeof(SkollaInputEvent) == 32,
    "SkollaInputEvent must stay 32 bytes; changing it breaks host bindings");
SKOLLA_STATIC_ASSERT(SKOLLA_ALIGNOF(SkollaInputEvent) == 16,
    "SkollaInputEvent must stay 16-byte aligned");

#ifdef __cplusplus
}
#endif

#endif /* SKOLLA_INPUT_EVENT_H */
