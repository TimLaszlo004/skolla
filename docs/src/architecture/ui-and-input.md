# Headless UI (RmlUi) & Input Routing

Skolla embeds **RmlUi `6.2`** behind pImpl in `src/ui/ui_system.cpp` to provide HTML/CSS-like (`.rml` / RCSS) HUDs, menus, sliders, buttons, and text fields — rendered completely headlessly into flat vertex/index/draw-command buffers inside `SkollaFrameSnapshot`.

---

## Zero-Dependency Headless Rendering

To keep desktop, Android, iOS, and WebGL builds 100% self-contained with zero FreeType or OS font dependencies:

- RmlUi is compiled with `RMLUI_FONT_ENGINE=none`, paired with Skolla's built-in **embedded 8x8 bitmap font engine** (default document font size `12px`, so text renders cleanly without needing external `.ttf` files or `font-*` declarations).
- Custom `RenderInterface` writes geometry straight into `FrameBuffer::ui_vertices` (`SkollaUIVertex`, 20 B), `FrameBuffer::ui_indices` (`uint32_t`), and `FrameBuffer::ui_commands` (`SkollaUIDrawCommand`, 28 B).
- **Textures**:
  - Engine-generated textures (such as the font atlas) are delivered via `SKOLLA_CMD_CREATE_TEXTURE` (raw RGBA8 premultiplied pixels inside `string_arena`) and released via `SKOLLA_CMD_RELEASE_TEXTURE`.
  - Image assets referenced by `.rml` arrive via `SKOLLA_CMD_REGISTER_ASSET`.
  - Both are guaranteed to be announced no later than the first frame that draws them.
  - **Everything is premultiplied alpha**: hosts blend with `(ONE, ONE_MINUS_SRC_ALPHA)`.
- **No stencil buffer required**: Axis-aligned clips emit hardware scissor rectangles (`scissor_x/y/w/h`); transformed or rounded containers are clipped on the CPU inside the engine.
- **Viewport sizing**: Hosts push `SKOLLA_INPUT_VIEWPORT` at startup and on every window resize (overriding the scene's `ui_viewport`). The engine confirms active dimensions via `SKOLLA_CMD_UI_VIEWPORT`.

---

## Non-Swallowing Input Contract

**Input is never swallowed by the UI.** Every raw `SkollaInputEvent` passes through RmlUi first, which stamps `SkollaInputEvent::ui_flags` before forwarding the full stream to every C++ and WASM gameplay system:

| Flag | Meaning |
|---|---|
| `SKOLLA_INPUT_UI_POINTER` | Pointer or touch is over visible/interactive UI, or is a drag that began on UI |
| `SKOLLA_INPUT_UI_TEXT` | Keyboard or `SKOLLA_INPUT_TEXT` event consumed by typing in a focused text field |
| `SKOLLA_INPUT_UI_HANDLED` | The UI actively handled the event (clicked a button, scrolled, moved focus, etc.) |

### Why This Design Prevents Stuck Keys & Ambiguity

- **Matched press/release flags**: A `RELEASE` event carries the **exact same `ui_flags`** as its matching `PRESS` (tracked per key, mouse button, and touch finger). A gameplay system can filter by `if (ev.ui_flags != 0) continue;` (or `ev.ui_flags & SKOLLA_INPUT_UI_TEXT`) without **ever** leaving a held movement key stuck when focus changes.
- **Key held before focus**: A key pressed *before* a text field gains focus still delivers its `RELEASE` unflagged to the game.
- **Hit-testing transparency**: Transparent full-screen `<body>` containers, layout wrappers, and plain labels let pointer input pass through to the game. An element blocks pointer input only if it (or an ancestor) is visually painted (background, border, decorator, image) or interactive (button, form control, listener, scrollable, draggable, `tab-index: auto`). Authors can override per element with `skolla-pointer="block"` or `skolla-pointer="pass"`.
- **Multi-touch isolation**: Only fingers whose initial touch landed on UI are forwarded to RmlUi; a second finger touching the gameplay canvas never disturbs an active UI gesture.
- **Typing shortcuts**: While typing in a text field, `F1–F12` and non-editing `Ctrl`/`Alt`/`Meta` shortcuts stay unflagged. Pressing `Escape` or clicking outside the UI leaves the text field.
- **Mouse-look safety**: Relative mouse motion (`SKOLLA_MOUSE_MOTION_RELATIVE`) never reaches the UI.

---

## Gamepad UI Navigation

Gamepad input drives RmlUi **only when a menu has navigation focus** (`SKOLLA_UI_NAV_FOCUS`) — i.e., when the focused element has `tab-index: auto` or the active document contains an `autofocus` element. A HUD without either never captures the gamepad.

- **D-pad & Left Stick**: Navigate between `tab-index: auto` elements (respecting RCSS `nav-*` rules first, then spatial proximity), repeating while held.
- **South Button (`A` / Cross)**: Activates the focused button/control.
- **East Button (`B` / Circle)**: Leaves a text field; otherwise reaches the game unflagged so the game decides how to close menus.
- **Stick safety**: A stick deflected before a menu opened remains the game's until centered, and centered stick values are never flagged so filtering games always observe stick release.
- **Host awareness**: Hosts receive `SKOLLA_CMD_UI_STATE` (`SKOLLA_UI_POINTER_OVER | SKOLLA_UI_TEXT_FOCUS | SKOLLA_UI_NAV_FOCUS`) whenever UI focus/hover state changes (useful for showing mobile soft keyboards or pausing host debug cameras).

---

## Canonical Input & 6DOF Pose Channels

Hosts act as thin translators into two strictly defined schemas:

1. **`SkollaInputEvent` (32 B, `skolla_input_event.h`)**:
   - `SKOLLA_INPUT_KEYBOARD`: USB HID Usage Page `0x07`-aligned `SkollaKeyCode` (`A–Z`, `0–9`, `F1–F12`, arrows, modifiers, etc.) so keybindings work identically across hosts and keyboard layouts.
   - `SKOLLA_INPUT_MOUSE`: Buttons (`PRIMARY`..`FORWARD`), absolute pixel or relative delta `MOVE`, and `SCROLL` (positive `y` scrolls content down).
   - `SKOLLA_INPUT_GAMEPAD`: W3C Gamepad API buttons (`SOUTH`, `EAST`, `WEST`, `NORTH`, shoulders, triggers, D-pad) and raw normalized axes (`[-1, 1]` sticks, `[0, 1]` triggers — deadzones and curves are applied engine-side for determinism).
   - `SKOLLA_INPUT_TOUCH`: Multi-touch separated by `device_instance_id` (finger ID).
   - `SKOLLA_INPUT_VR`: Controller buttons and analog axes.
   - `SKOLLA_INPUT_TEXT`: Committed UTF-32 Unicode codepoints for text inputs / IME.
   - `SKOLLA_INPUT_VIEWPORT`: Drawable viewport dimensions and DPI scale.
2. **`SkollaPoseEvent` (48 B, `skolla_pose_event.h`)**:
   - Dedicated channel via `skolla_engine_push_poses()` for `HEAD`, `LEFT_HAND`, `RIGHT_HAND`, and auxiliary `TRACKER` 6DOF poses in canonical RH Y-up meters.
   - Drives gameplay, IK, and spatial audio inside the simulation while XR render-camera late-latching and reprojection stay host-side for minimal motion-to-photon latency.
