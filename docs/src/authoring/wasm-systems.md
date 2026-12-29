# Writing WASM Gameplay Systems

Gameplay systems in Skolla are standalone `wasm32` modules implementing **Skolla WASM ABI v2** (`src/wasm/wasm_abi.h`). You can author them in **C11**, **Rust (`#![no_std]`)**, **C++**, **Zig**, or **WAT**.

---

## Required & Optional Exports

Modules **must not import any functions** from the host. Everything is communicated via linear memory:

| Export | Required? | Signature | Purpose |
|---|---|---|---|
| `memory` | Yes | Linear memory | Shared guest/host transfer arena |
| `wasm_system_descriptor` | Yes | `() -> u32` | Returns byte offset of static `SkollaWasmSystemDesc` (96 B) |
| `wasm_system_update` | Yes | `(f32 dt, u32 entity_count)` | Invoked **once** per tick with bulk-gathered ECS slices |
| `wasm_system_bind` | If `context_offset == 0` | `(u32 ctx_ptr)` | Receives `SkollaWasmFrameContext*` whenever the host allocates/grows the arena |
| `wasm_system_init` | Optional | `()` | Called once at load *before* `wasm_system_bind` / `wasm_alloc` |
| `wasm_system_shutdown` | Optional | `()` | Called once before module unload |
| `wasm_alloc` / `wasm_free` | Optional | `(u32) -> u32` / `(u32)` | Optional guest allocator; when omitted, the host uses `memory.grow` automatically |

---

## Component Slices (`read_mask` & `write_mask`)

Declare only the components your system needs in `SkollaWasmSystemDesc`:

| Bit | Name | Struct (Size) | Access |
|---|---|---|---|
| `1 << 0` | `SKOLLA_WASM_COMP_LOCAL_TRANSFORM` | `SkollaWasmTransform` (40 B) | R/W |
| `1 << 1` | `SKOLLA_WASM_COMP_WORLD_TRANSFORM` | `SkollaWasmTransform` (40 B) | Read-Only |
| `1 << 2` | `SKOLLA_WASM_COMP_RENDERABLE` | `SkollaWasmRenderable` (12 B: `asset_id`, `flags`, `tint_rgba`) | R/W |
| `1 << 3` | `SKOLLA_WASM_COMP_PHYSICS_BODY` | `SkollaWasmPhysicsBody` (32 B: `vx/y/z`, `wx/y/z`, `mass`, `motion_type`) | R/W velocities |
| `1 << 4` | `SKOLLA_WASM_COMP_SCRIPT_DATA` | `SkollaWasmScriptData` (64 B: `kind`, `flags`, `u0`, `u1`, `f[12]`) | R/W |

- Set `script_kind != 0` to automatically filter entities to those whose `ScriptData::kind == script_kind`.
- The engine skips scattering records that are left **bit-identical** and rejects non-finite (`NaN`/`Inf`) floats.

---

## System Flags (`SkollaWasmSystemDesc::flags`)

| Flag | Effect |
|---|---|
| `SKOLLA_WASM_FLAG_READ_INPUT` | Bulk-copies frame `SkollaInputEvent[]` into `ctx->input_events_ptr` |
| `SKOLLA_WASM_FLAG_READ_POSES` | Bulk-copies frame `SkollaPoseEvent[]` into `ctx->pose_events_ptr` |
| `SKOLLA_WASM_FLAG_EMIT_COMMANDS` | Allocates `ctx->commands_ptr` (`SkollaWasmCommand[command_capacity]`) + `ctx->string_arena_ptr` |
| `SKOLLA_WASM_FLAG_FIXED_STEP` | Schedules system inside the 60 Hz fixed physics accumulator |
| `SKOLLA_WASM_FLAG_READ_UI_EVENTS` | Bulk-copies RmlUi DOM events (`CLICK`, `CHANGE`, `SUBMIT`) into `ctx->ui_events_ptr` |

---

## Deferred Commands (`SkollaWasmCommandType`)

Instead of calling host functions, a system writes 64-byte `SkollaWasmCommand` structs into `ctx->commands_ptr` and increments `ctx->command_count`. After `wasm_system_update()` returns, the engine executes them in bulk:

| Category | Commands |
|---|---|
| **Entities & Hierarchy** | `SPAWN_ENTITY`, `DESTROY_ENTITY`, `SET_SCRIPT_DATA`, `ATTACH_CHILD`, `DETACH_CHILD`, `REGISTER_ASSET`, `UNREGISTER_ASSET` |
| **Physics** | `ADD_RIGID_BODY`, `APPLY_IMPULSE`, `APPLY_FORCE`, `SET_LINEAR_VELOCITY`, `TELEPORT`, `SET_GRAVITY` |
| **Camera & Time** | `SET_CAMERA`, `SET_TIME_SCALE` (`0` = paused, `1` = normal) |
| **Audio** | `AUDIO_PLAY`, `AUDIO_CONTROL`, `AUDIO_BUS_VOLUME` |
| **UI DOM Mutations** | `UI_SET_TEXT`, `UI_SET_PROPERTY`, `UI_SET_CLASS`, `UI_SET_VALUE`, `UI_FOCUS` |
| **Haptics & Host** | `EMIT_HAPTIC`, `HOST_ACTION` (`QUIT`, `RELOAD`) |

> **Tip (`entity_id == 0` chaining):** `SET_SCRIPT_DATA` and `ADD_RIGID_BODY` with `entity_id = 0` automatically target the entity created by the immediately preceding `SPAWN_ENTITY` command in the same frame!

---

## Minimal Example in Freestanding C11

From `tests/guest/c_system.c`:

```c
#include "wasm/wasm_abi.h"

#define GUEST_EXPORT(name) __attribute__((export_name(name)))

static const SkollaWasmFrameContext* g_ctx;

static const SkollaWasmSystemDesc g_desc = {
    .abi_version = SKOLLA_WASM_ABI_VERSION,
    .struct_size = sizeof(SkollaWasmSystemDesc),
    .read_mask   = SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_SCRIPT_DATA,
    .write_mask  = SKOLLA_WASM_COMP_LOCAL_TRANSFORM | SKOLLA_WASM_COMP_SCRIPT_DATA,
    .name        = "BobbingSystem",
};

GUEST_EXPORT("wasm_system_descriptor") uint32_t descriptor(void) {
    return (uint32_t)&g_desc;
}

GUEST_EXPORT("wasm_system_bind") void bind(uint32_t ctx) {
    g_ctx = (const SkollaWasmFrameContext*)ctx;
}

GUEST_EXPORT("wasm_system_update") void update(float dt, uint32_t count) {
    SkollaWasmTransform*  transforms = (SkollaWasmTransform*)g_ctx->local_transforms_ptr;
    SkollaWasmScriptData* scripts    = (SkollaWasmScriptData*)g_ctx->script_data_ptr;

    for (uint32_t i = 0; i < count; ++i) {
        transforms[i].py += scripts[i].f[0] * dt;
        scripts[i].u0 += 1u;
    }
}
```

Compile with stock `clang` + `wasm-ld`:

```bash
clang --target=wasm32 -std=c11 -O2 -ffreestanding -fno-builtin \
      -nostdlib -Wl,--no-entry -Iinclude -Isrc game.c -o game.wasm
```

---

## Minimal Example in Freestanding Rust (`#![no_std]`)

`skolla new my_game` generates a complete `#![no_std]` Rust template (`src/game.rs`) with `#[repr(C)]` ABI structs and zero external crates. Compile directly with:

```bash
rustc --edition 2021 --target wasm32-unknown-unknown -O \
      --crate-type cdylib src/game.rs -o game.wasm
```

Or simply run `skolla build-dir`.
