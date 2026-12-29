# Building HUDs & Menus with RmlUi

Skolla renders all game UI via **RmlUi 6.2** using declarative `.rml` markup (HTML-like) and RCSS (CSS-like) stylesheets — no host-specific Unity uGUI/UIToolkit or Godot Control authoring required.

---

## Loading a Document

Declare the virtual viewport and one or more documents in `skolla_scene.txt`:

```text
ui_viewport 1280 720 1
ui_document ui/game.rml
```

When the host window resizes, it sends `SKOLLA_INPUT_VIEWPORT`, updating the RmlUi context size automatically.

---

## Handling UI Events in WASM

1. Set `SKOLLA_WASM_FLAG_READ_UI_EVENTS` and `SKOLLA_WASM_FLAG_EMIT_COMMANDS` in `SkollaWasmSystemDesc::flags`.
2. Each frame, iterate `ctx->ui_events_ptr[0 .. ctx->ui_event_count]`:

```c
const SkollaWasmUiEvent* events = (const SkollaWasmUiEvent*)g_ctx->ui_events_ptr;
for (uint32_t i = 0; i < g_ctx->ui_event_count; ++i) {
    const SkollaWasmUiEvent* ev = &events[i];
    if (ev->event_type == SKOLLA_WASM_UI_EVENT_CLICK) {
        /* Switch on ev->element_id_hash (FNV-1a 32-bit) or compare ev->element_id */
    } else if (ev->event_type == SKOLLA_WASM_UI_EVENT_CHANGE &&
               (ev->flags & SKOLLA_WASM_UI_FLAG_HAS_FLOAT)) {
        /* Slider / numeric input changed: read ev->float_value */
    }
}
```

Each `SkollaWasmUiEvent` (48 B) provides:
- `event_type`: `CLICK`, `CHANGE`, or `SUBMIT`
- `element_id_hash`: Precomputed **FNV-1a 32-bit** hash of `element_id` for `O(1)` `switch` dispatch
- `element_id[32]`: NUL-terminated element ID string
- `float_value` & `flags`: Parsed numeric value (`SKOLLA_WASM_UI_FLAG_HAS_FLOAT`) and checkbox state (`SKOLLA_WASM_UI_FLAG_CHECKED`)

---

## Updating the DOM from WASM

WASM systems update HUD bars, labels, classes, slider values, and gamepad focus via deferred commands using `ctx->string_arena_ptr`:

| Command | Effect |
|---|---|
| `SKOLLA_WASM_CMD_UI_SET_TEXT` | Sets inner text of element `id` (e.g. HP text, timer, kill count) |
| `SKOLLA_WASM_CMD_UI_SET_PROPERTY` | Sets an RCSS property on element `id` (e.g. `width` = `"65%"` for XP/HP bars) |
| `SKOLLA_WASM_CMD_UI_SET_CLASS` | Adds or removes a CSS class (e.g. toggling `.hidden` on pause/level-up modals) |
| `SKOLLA_WASM_CMD_UI_SET_VALUE` | Updates the `value` attribute of an `<input>` slider or text field |
| `SKOLLA_WASM_CMD_UI_FOCUS` | Moves UI focus to an element (or blurs focus when `id_len == 0`) |

---

## Pointer Pass-Through & Gamepad Focus Tips

- **Transparent HUD overlays**: Because Skolla's hit-testing ignores unpainted containers (`<body>`, layout `<div>`s, plain text), full-screen HUD wrappers automatically let mouse clicks and touches reach your 3D world. Use `skolla-pointer="block"` or `skolla-pointer="pass"` to override on any element.
- **Gamepad-navigable menus**: Add `tab-index: auto;` in RCSS to interactive buttons and sliders inside modal menus, and call `SKOLLA_WASM_CMD_UI_FOCUS` on the first button when opening the menu (and blur with `id_len = 0` when returning to gameplay).
- **Default font**: Every document starts with a built-in 12px bitmap font — no `.ttf` assets are required, and `font-size` scales cleanly.
- **Premultiplied alpha**: All UI colors and textures use premultiplied alpha `(ONE, ONE_MINUS_SRC_ALPHA)` across all hosts.
