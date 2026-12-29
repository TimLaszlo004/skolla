# Scene Manifest Grammar (`skolla_scene.txt`)

When `skolla_engine_create()` is given a `project_root_path`, the engine automatically loads `<project_root_path>/skolla_scene.txt` using the **transactional scene loader** (`src/core/scene_loader.cpp`).

- **Whitespace-separated tokens**, UTF-8 BOM stripped automatically on line 1.
- **`#`** at the start of a token begins a line comment.
- **Locale-independent parsing**: Numbers always use `.` decimals regardless of host OS locale; `NaN`, `Inf`, overflow, subnormal floats, and trailing garbage are strictly rejected.
- **Transactional safety**: The entire file (plus referenced WASM modules, skeletons, animations, and UI documents) is parsed and validated into staging memory *before* anything commits. A single malformed line aborts cleanly with zero partial state left behind.

---

## Top-Level Directives

### `gravity`
Sets world physics gravity in RH Y-up m/s² (default `0 -9.81 0`).
```text
gravity <x> <y> <z>
# Example:
gravity 0 -20 0
```

### `physics_limits`
Configures Jolt Physics up-front capacities (default `16384 65536 20480`). Raise `pairs` and `contacts` for large dynamic piles (each contact constraint allocates ~1 KB in the temp arena).
```text
physics_limits <bodies> <pairs> <contacts>
# Example:
physics_limits 32768 131072 40960
```

### `asset`
Declares a host asset (`SKOLLA_CMD_REGISTER_ASSET`). Everything from the third token onward (minus trailing comments) is preserved verbatim as the asset URI (`.glb` meshes, `.wav` audio, `.png`/`.jpg` textures).
```text
asset <id> <uri>
# Examples:
asset 1   assets/hero.glb
asset 100 audio/bgm.wav
```

### `wasm_system`
Loads a `.wasm` gameplay system (or its `.aot` sibling in Compiled Mode) relative to the scene directory.
```text
wasm_system <path> [name <n>] [priority <p>] [after <dep>] [before <dep>] [instruction_budget <n>]
# Examples:
wasm_system game.wasm name VampireSurvivors
wasm_system ai.wasm priority 10 after PhysicsSync
```

### `wasm_graph`
Optional precalculated component-dependency graph file (defaults to `skolla_systems.graph` beside the scene file when present).
```text
wasm_graph <path>
```

### `skeleton` & `animation`
Loads binary `.ozz` skeletal assets relative to the scene directory (validated against truncation and out-of-bounds keys on load). Optional `[bones]` is a newline-delimited joint name file matching the mesh's bone index order.
```text
skeleton <name> <path> [bones_order.txt]
animation <name> <path>
```

### `ui_viewport` & `ui_document`
Sets the initial virtual RmlUi viewport (default `1280 720 1`; overridden at runtime whenever the host sends `SKOLLA_INPUT_VIEWPORT`) and loads `.rml` UI documents (visible by default unless `hidden` is specified).
```text
ui_viewport <width> <height> [dp_ratio]
ui_document <path> [hidden]
```

### `camera`
Configures the initial engine-driven camera in canonical RH Y-up space.
```text
camera pos <x> <y> <z> look <tx> <ty> <tz> [fov <deg>] [near <n>] [far <f>]
# Example:
camera pos 0 22 14 look 0 0 0 fov 50 near 0.2 far 200
```

### `wave_grid`
Convenience directive that spawns `nx * ny` entities tagged with `DemoWave` (useful for stress testing instancing).
```text
wave_grid <nx> <ny> <spacing> <asset_id>
```

---

## Spawning Entities (`entity`)

```text
entity <name>
    [parent <parent_name>]
    [pos <x> <y> <z>]
    [rot <rx_deg> <ry_deg> <rz_deg>]
    [scale <s> | <sx> <sy> <sz>]
    [asset <asset_id>]
    [no_shadow]
    [hidden]
    [orbit <speed_rad_per_sec>]
    [script <kind>] [script_flags <u32>] [script_u0 <u32>] [script_u1 <u32>] [script_f <0..11> <float>]
    [skeleton <skel_name>] [anim <anim_name>] [anim_speed <f>] [anim_loop <0|1>]
    [body static|kinematic|dynamic]
    [mass <kg>] [friction <f>] [restitution <r>] [ccd]
    [collider box <hx> <hy> <hz> | sphere <r> | capsule <r> <half_height>]
```

### Entity Rules & Tips

- **Parenting**: `parent <name>` must reference an entity declared earlier in the file.
- **Rotations**: `rot rx ry rz` uses degrees in `Y * X * Z` Euler order (RH Y-up).
- **Default collider**: If `body` is specified without `collider`, the engine creates a box collider matching the entity's world scale.
- **Compound shapes**: A child of a `body dynamic` entity that specifies `collider ...` (with either no `body` or `body static`) automatically becomes part of that Dynamic body's Jolt `MutableCompoundShape`.
- **CCD**: `ccd` enables Jolt `LinearCast` continuous collision detection and requires `body dynamic`.
- **`script` fields**: `script <kind>` attaches a 64-byte `ScriptData` component initialized with `kind`, optional `u0`/`u1`/`flags`, and any of the 12 float slots `script_f 0 .. 11 <value>`.

---

## Complete Minimal Example

```text
gravity 0 -9.81 0

asset 1 assets/floor.glb
asset 2 assets/crate.glb

camera pos 0 5 10 look 0 1 0 fov 55 near 0.1 far 200

ui_viewport 1280 720 1
ui_document ui/main.rml

wasm_system game.wasm name MainSystem

entity Floor pos 0 -0.5 0 asset 1 no_shadow body static collider box 20 0.5 20
entity Crate pos 0 4 0 asset 2 script 1 script_f 0 1.5 body dynamic mass 5 collider box 0.5 0.5 0.5
```
