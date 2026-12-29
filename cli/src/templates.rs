pub const PACKAGE_JSON: &str = r#"{
  "schema_version": 1,
  "package_id": "{{PACKAGE_ID}}",
  "title": "{{TITLE}}",
  "version": "0.1.0",
  "engine_abi": 2,
  "entry_scene": "skolla_scene.txt",
  "description": "{{TITLE}} — a Skolla game package.",
  "authors": [],
  "tags": [],
  "permissions": {
    "net": []
  }
}
"#;

pub const SCENE_MANIFEST: &str = r#"# {{TITLE}} — Skolla scene manifest.
# Grammar reference: engine src/core/scene_loader.h
# '#' starts a comment. Everything below is a working starting point:
# drop .glb files into assets/, uncomment the asset/entity lines, and the
# wasm_system line points at the module produced by `skolla build-dir`.

gravity 0 -9.81 0

# asset 1 assets/hero.glb

camera pos 0 3 6 look 0 1 0 fov 60 near 0.1 far 200

ui_viewport 1280 720 1
ui_document ui/main.rml

wasm_system game.wasm name MainSystem

# entity Hero pos 0 0 0 asset 1 script 1
"#;

pub const MAIN_RML: &str = r#"<rml>
<head>
<style>
body {
    position: absolute;
    width: 1280px;
    height: 720px;
    font-family: LatoLatin-Regular, sans-serif;
    color: white;
}
#hud {
    position: absolute;
    left: 24px;
    top: 24px;
    font-size: 28px;
}
#btn-quit {
    position: absolute;
    right: 24px;
    top: 24px;
    width: 110px;
    height: 34px;
    background-color: #333;
    border: 1px #888;
    border-radius: 6px;
}
#btn-quit:hover { background-color: #555; }
</style>
</head>
<body>
    <div id="hud">{{TITLE}}</div>
    <button id="btn-quit">Quit</button>
</body>
</rml>
"#;

pub const PACKAGE_README: &str = r#"# {{TITLE}}

A Skolla game package.

## Quickstart

1. `skolla build-dir` — stage `build/` and compile `src/game.rs` (Rust) or
   `src/game.c` (C) into `game.wasm`.
2. `skolla validate` — check the manifest and every referenced file.
3. `skolla serve build` — serve the staged package for the game browser.
4. Drop `.glb` meshes into `assets/`, declare them with `asset <id> <path>`
   lines in `skolla_scene.txt`, and spawn them with `entity ... asset <id>`.

## Layout

| Path                | Purpose                                            |
|---------------------|----------------------------------------------------|
| `skolla_package.json` | Package metadata used by the browser / build tools |
| `skolla_scene.txt`    | Scene manifest (entities, assets, UI, wasm)        |
| `ui/main.rml`       | RmlUi HUD document                                 |
| `assets/`           | glTF 2.0 `.glb` meshes                             |
| `src/game.rs`       | Gameplay system (wasm32, SkollaWasm ABI v2)          |

Gameplay ABI: engine `src/wasm/wasm_abi.h`. Platform roadmap:
`docs/skolla-platform-todo.md` in the engine repository.
"#;

pub const GAME_RS: &str = r#"//! {{TITLE}} — Skolla gameplay system (SkollaWasm ABI v2).
//!
//! Build (from the package root):
//!   rustc --edition 2021 --target wasm32-unknown-unknown -O \
//!         --crate-type cdylib src/game.rs -o game.wasm
//! or simply: `skolla build-dir`.
//!
//! ABI reference: engine src/wasm/wasm_abi.h. The host gathers matching ECS
//! components into linear memory, calls `wasm_system_update(dt, count)` once
//! per tick, then scatters `write_mask` components back. Modules must not
//! import anything; all host data arrives through the frame context.

#![no_std]

use core::sync::atomic::{AtomicU32, Ordering};

const ABI_VERSION: u32 = 2;
const COMP_LOCAL_TRANSFORM: u32 = 1 << 0;

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop {}
}

#[repr(C)]
pub struct SkollaWasmTransform {
    pub px: f32,
    pub py: f32,
    pub pz: f32,
    pub qx: f32,
    pub qy: f32,
    pub qz: f32,
    pub qw: f32,
    pub sx: f32,
    pub sy: f32,
    pub sz: f32,
}

#[repr(C)]
pub struct SkollaWasmSystemDesc {
    pub abi_version: u32,
    pub struct_size: u32,
    pub read_mask: u32,
    pub write_mask: u32,
    pub flags: u32,
    pub script_kind: u32,
    pub priority: i32,
    pub context_offset: u32,
    pub arena_offset: u32,
    pub arena_size: u32,
    pub max_commands: u32,
    pub reserved0: u32,
    pub name: [u8; 48],
}

#[repr(C)]
pub struct SkollaWasmFrameContext {
    pub entity_count: u32,
    pub entity_ids_ptr: u32,
    pub local_transforms_ptr: u32,
    pub world_transforms_ptr: u32,
    pub renderables_ptr: u32,
    pub physics_bodies_ptr: u32,
    pub script_data_ptr: u32,
    pub input_events_ptr: u32,
    pub input_event_count: u32,
    pub pose_events_ptr: u32,
    pub pose_event_count: u32,
    pub commands_ptr: u32,
    pub command_capacity: u32,
    pub command_count: u32,
    pub string_arena_ptr: u32,
    pub string_arena_capacity: u32,
    pub frame_index: u64,
    pub delta_time: f32,
    pub unscaled_delta_time: f32,
    pub time_scale: f32,
    pub ui_events_ptr: u32,
    pub ui_event_count: u32,
    pub reserved0: u32,
}

const _: () = assert!(core::mem::size_of::<SkollaWasmTransform>() == 40);
const _: () = assert!(core::mem::size_of::<SkollaWasmSystemDesc>() == 96);
const _: () = assert!(core::mem::size_of::<SkollaWasmFrameContext>() == 96);

const fn name_bytes(s: &[u8]) -> [u8; 48] {
    let mut out = [0u8; 48];
    let mut i = 0;
    while i < s.len() && i < 47 {
        out[i] = s[i];
        i += 1;
    }
    out
}

static SYSTEM_DESC: SkollaWasmSystemDesc = SkollaWasmSystemDesc {
    abi_version: ABI_VERSION,
    struct_size: core::mem::size_of::<SkollaWasmSystemDesc>() as u32,
    read_mask: COMP_LOCAL_TRANSFORM,
    write_mask: COMP_LOCAL_TRANSFORM,
    flags: 0,
    script_kind: 0,
    priority: 0,
    context_offset: 0,
    arena_offset: 0,
    arena_size: 0,
    max_commands: 0,
    reserved0: 0,
    name: name_bytes(b"MainSystem"),
};

static CONTEXT_ADDR: AtomicU32 = AtomicU32::new(0);

#[no_mangle]
pub extern "C" fn wasm_system_descriptor() -> u32 {
    &SYSTEM_DESC as *const SkollaWasmSystemDesc as u32
}

#[no_mangle]
pub extern "C" fn wasm_system_bind(ctx_ptr: u32) {
    CONTEXT_ADDR.store(ctx_ptr, Ordering::Relaxed);
}

#[no_mangle]
pub extern "C" fn wasm_system_update(dt: f32, _entity_count: u32) {
    let ctx = CONTEXT_ADDR.load(Ordering::Relaxed) as *const SkollaWasmFrameContext;
    if ctx.is_null() {
        return;
    }
    let ctx = unsafe { &*ctx };
    if ctx.entity_count == 0 || ctx.local_transforms_ptr == 0 {
        return;
    }
    let transforms = unsafe {
        core::slice::from_raw_parts_mut(
            ctx.local_transforms_ptr as *mut SkollaWasmTransform,
            ctx.entity_count as usize,
        )
    };
    for t in transforms.iter_mut() {
        t.px += dt * 0.75;
    }
}
"#;

pub const GAME_C: &str = r#"/*
 * {{TITLE}} — Skolla gameplay system (SkollaWasm ABI v2).
 *
 * Build (from the package root, ENGINE = engine repository root):
 *   clang --target=wasm32 -std=c11 -O2 -ffreestanding -fno-builtin \
 *         -Wall -Wextra -nostdlib -Wl,--no-entry \
 *         -I"$ENGINE/include" -I"$ENGINE/src" src/game.c -o game.wasm
 * or simply: `skolla build-dir` (auto-locates the engine headers).
 *
 * ABI reference: engine src/wasm/wasm_abi.h.
 */

#include "wasm/wasm_abi.h"

#define GUEST_EXPORT(name) __attribute__((export_name(name)))

static const SkollaWasmFrameContext* g_ctx;

static const SkollaWasmSystemDesc g_desc = {
    .abi_version = SKOLLA_WASM_ABI_VERSION,
    .struct_size = sizeof(SkollaWasmSystemDesc),
    .read_mask = SKOLLA_WASM_COMP_LOCAL_TRANSFORM,
    .write_mask = SKOLLA_WASM_COMP_LOCAL_TRANSFORM,
    .name = "MainSystem",
};

GUEST_EXPORT("wasm_system_descriptor")
uint32_t wasm_system_descriptor(void) { return (uint32_t)(uintptr_t)&g_desc; }

GUEST_EXPORT("wasm_system_bind")
void wasm_system_bind(uint32_t ctx_ptr) { g_ctx = (const SkollaWasmFrameContext*)(uintptr_t)ctx_ptr; }

GUEST_EXPORT("wasm_system_update")
void wasm_system_update(float dt, uint32_t entity_count)
{
    (void)entity_count;
    if (g_ctx == NULL || g_ctx->entity_count == 0 || g_ctx->local_transforms_ptr == 0)
        return;
    SkollaWasmTransform* t = (SkollaWasmTransform*)(uintptr_t)g_ctx->local_transforms_ptr;
    for (uint32_t i = 0; i < g_ctx->entity_count; ++i)
        t[i].px += dt * 0.75f;
}
"#;

pub const GAME_PY: &str = r#""""{{TITLE}} — Skolla gameplay system (SkollaWasm ABI v2), Python edition.

The engine runs gameplay as wasm32 modules exporting:

    wasm_system_descriptor() -> offset of a 96-byte SkollaWasmSystemDesc
    wasm_system_update(dt: float, entity_count: int) -> None

Python -> wasm32 compilation is on the platform roadmap (py2wasm /
RustPython / MicroPython backends — see docs/skolla-platform-todo.md).
Until a backend lands, use `--lang rust` or `--lang c` for modules that
actually run. This file pins the intended logic and the exact binary
layout so gameplay code can be written and simulated now and compiled
unchanged later.
"""

import struct

ABI_VERSION = 2
COMP_LOCAL_TRANSFORM = 1 << 0

SYSTEM_DESC = struct.pack(
    "<12I48s",
    ABI_VERSION,               # abi_version
    96,                        # struct_size
    COMP_LOCAL_TRANSFORM,      # read_mask
    COMP_LOCAL_TRANSFORM,      # write_mask
    0,                         # flags
    0,                         # script_kind
    0,                         # priority
    0, 0, 0, 0, 0,             # context/arena/max_commands/reserved
    b"MainSystem",             # name[48]
)

TRANSFORM = struct.Struct("<10f")


def wasm_system_descriptor() -> int:
    return id(SYSTEM_DESC)


def wasm_system_update(dt: float, entity_count: int, local_transforms=None) -> None:
    if local_transforms is None:
        return
    for i in range(entity_count):
        t = list(TRANSFORM.unpack_from(local_transforms, i * TRANSFORM.size))
        t[0] += dt * 0.75
        TRANSFORM.pack_into(local_transforms, i * TRANSFORM.size, *t)
"#;
