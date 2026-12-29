# Skolla-Game Engine: Architecture Reference

High-level diagrams, ownership rules, canonical input/pose contract, and
memory-alignment reference for the C-ABI v2 boundary. The authoritative
specification is `skolla-implementation-plan.md`.

## Bootstrap & Ownership

The Skolla is a **passive, headless C++20 shared library** — it has no
process, window, camera, or OS event pump of its own. The **host game engine**
(Unity, Godot, Unreal) owns the OS process, window, camera, and render loop:

```text
User launches app -> Host engine boots -> Host calls skolla_engine_create(&config)
  (Interpreted Mode: loads scene/WASM/UI from project_root_path;
   Compiled Mode: consumes baked AOT/archetype data)
-> Per frame:
   skolla_engine_push_input(...) / skolla_engine_push_poses(...)
   -> skolla_engine_step(dt)      (main thread OR dedicated sim worker thread)
   -> skolla_engine_swap_and_poll(&snapshot)
   -> Host rasterizes pre-grouped batches & triggers haptics/async asset loads
```

## One-Way Data Flow & Canonical Space

```text
+------------------+  input/  +---------------------------------+  flat  +-------------------+
| Host Game Engine |  poses   |        Skolla (headless)   |  POD   | Host Game Engine  |
| (Unity/Godot/    |--------->|  EnTT ECS  hierarchy  physics   |------->| (render & audio)  |
|  Unreal)         |  SPSC    |  WASM sys  UI (RmlUi) anim(ozz) | triple |  GPU instancing   |
|  thin translator |  rings   |  batcher   durable cmd channel  | buffer |  async assets/rumble|
+------------------+          +---------------------------------+        +-------------------+
        ^                                                                         |
        |                 NEVER: engine queries scene state from host             |
        +-------------------------------------------------------------------------+
```

* **Canonical Coordinate System:** Right-handed, Y-up, meters, forward `-Z`,
  counter-clockwise positive rotations (matches Jolt Physics, glTF 2.0,
  ozz-animation, and Godot). Left-handed hosts (Unity, Unreal) perform the
  Z-mirror conversion (`pos(x,y,-z)`, `quat(-x,-y,z,w)`) at their boundary.

## Frame Pipeline & Wait-Free Concurrency

```text
skolla_engine_push_input()  --> [cache-line-padded SPSC InputQueue (2048)] --+
skolla_engine_push_poses()  --> [cache-line-padded SPSC PoseQueue  (512) ] --+
                                                                           v
skolla_engine_step(dt):   bulk drain rings -> systems -> O(1) RootTag hierarchy DFS
                       -> flatten visible transforms grouped into SkollaRenderBatch
                       -> write FrameBuffer[write_idx_]
                       -> push CommandChunk (if any) to atomic pending_cmd_head_
                       -> atomic exchange on triple-buffer mailbox_
                                                                           |
                                                                           v
skolla_engine_swap_and_poll(): atomic exchange mailbox_ -> read_idx_ (if newer)
                           + atomic steal pending_cmd_head_ -> FIFO host_commands_
```

* **Triple Buffering (State):** Simulation exclusively owns `write_idx_`, host
  exclusively owns `read_idx_`, and `mailbox_` hands off completed frames
  wait-free. Repeated polls without an intervening `step()` stay on `read_idx_`
  (never flip backward to stale frames).
* **Durable Command Channel (Deltas):** Lifecycle (`REGISTER_ASSET`,
  `UNREGISTER_ASSET`, `INSTANTIATE`, `DESTROY`), `HAPTIC`, UI texture
  (`CREATE_TEXTURE`, `RELEASE_TEXTURE`) and UI change (`UI_VIEWPORT`,
  `UI_STATE`) commands travel on
  a separate wait-free atomic chunk chain stamped with `frame_index`. On
  `poll()`, chunks are buffered in a host-owned FIFO and released only once
  `chunk.frame_index <= read_snapshot.frame_index`, guaranteeing commands are
  **never dropped**, **never replayed**, and **never delivered ahead of the
  state frame** that produced them. Steady-state frames perform zero heap
  allocations.

## Physics Rules & Limits

* Dynamic bodies are simulated in world space. Static and Kinematic bodies
  follow their parent.
* A solid Static collider below a Dynamic body (in a scene file: a child with a
  `collider` and no `body`) is part of that body's compound shape. Hits on it
  move the body, `mass` stays the body's total, and the body's friction and
  restitution apply. Moving it updates the shape without allocating.
* Kinematic bodies and sensors below a Dynamic body stay bodies of their own:
  they never collide with it and add no mass or shape to it.
* Jolt capacities default to 16384 bodies, 65536 body pairs, and 20480 contact
  constraints. Exceeding pairs or contacts drops collisions (logged); raise them
  with the `physics_limits <bodies> <pairs> <contacts>` scene directive.
* Continuous collision detection is off by default. Enable it per small, fast
  body (`RigidBody::continuous_collision`, scene token `ccd`). It covers Dynamic
  non-sensor bodies only, and not collisions missed by rotating.

## Platforms

* Desktop and Android: shared library (`DllImport("skolla_engine")`).
* iOS and WebGL: one static library with Jolt merged in,
  `static/libskolla_engine.a`, linked into the player (`DllImport("__Internal")`).
  `just build-ios` (on a Mac) and `just build-webgl` (with Unity's own
  Emscripten). Put it in `Assets/Plugins/iOS` or `Assets/Plugins/WebGL`.
* WebGL has no threads (no simulation worker or physics job threads) and no C++
  exception handling (a C++ exception aborts).

## Unity Host

`SkollaHost.Frame()` forwards the window size and all Input System devices
(`SkollaInputForwarder`: keyboard, text, mouse, touch, gamepads). `SkollaUIRenderer`
draws the overlay from `OnGUI` with `Resources/SkollaUI.shader`, one submesh and
scissor per draw command, uploading engine vertices unchanged. In linear color
projects it converts to linear only where the output is re-encoded (the WebGL
player); set `TargetIsLinear` for other such targets.

## CPU Baseline

x86-64 builds require SSE4.2 and POPCNT only: AVX, AVX2, F16C, LZCNT, TZCNT and
FMA are switched off in `CMakeLists.txt`. ARM builds use NEON. Release builds use
link-time optimization (`-DSKOLLA_ENABLE_LTO=OFF` to disable; RmlUi is built
without it).

## Input, Pose & Haptic Contract

* **Host as Thin Translator:** Consistency across Unity, Godot, and Unreal is
  guaranteed by the canonical ABI schema, not engine-side OS capture. Hosts
  translate native input into `SkollaInputEvent` (32 B) and 6DOF XR/tracker poses
  into `SkollaPoseEvent` (48 B) in canonical RH Y-Up space.
* **Canonical Namespaces (`skolla_input_event.h`):**
  * `SkollaInputDeviceType`: `KEYBOARD`, `MOUSE`, `GAMEPAD`, `TOUCH` (multi-touch
    via `device_instance_id` finger id), `VR`, `TEXT` (UTF-32 codepoints
    for RmlUi text input / IME), and `VIEWPORT` (host drawable size).
  * Mouse `MOVE` is an absolute viewport position, or a raw delta with
    `code = SKOLLA_MOUSE_MOTION_RELATIVE` (mouse-look; never reaches the UI).
    Positive scroll `y` scrolls content down.
  * Canonical enums: `SkollaKeyCode` (USB HID Usage Page 0x07 aligned),
    `SkollaMouseButton`, W3C-aligned `SkollaGamepadButton` & `SkollaGamepadAxis`
    (raw normalized values; deadzones/curves applied engine-side for
    cross-host determinism), `SkollaVRButton`, `SkollaVRAxis`.
* **6DOF Pose Channel (`skolla_pose_event.h`):** Dedicated 48-byte channel via
  `skolla_engine_push_poses()`. Head poses feed gameplay, IK, and spatial audio;
  XR render-camera late-latching and frame reprojection **must** stay host-side.
* **Haptics (`SKOLLA_CMD_HAPTIC`):** Delivered on the durable command queue with
  parameters packed directly into integer fields (`handle_id = device_instance_id`,
  `secondary_id = (SkollaHapticSlot << 16) | amplitude_u16`, `payload = duration_ms`)
  so binary data is never read unaligned from `string_arena`.
* **Overflow:** a full `InputQueue` drops events (`SKOLLA_ERR_QUEUE_FULL`). The
  next `step()` logs it and releases all held keys (gameplay and UI, without
  clicking anything), so a lost `RELEASE` cannot leave a key stuck.
* **ABI Versioning & Evolution:** `skolla_engine_create` checks `abi_version` and
  `struct_size`; `push_input` / `push_poses` check `event_stride`. Reserved
  fields are consumed before growing structs; host bindings ship in lockstep
  with the native library.

## UI Contract

**Input is never swallowed.** The UI sees each event first and writes
`SkollaInputEvent::ui_flags`; every gameplay system (C++ or WASM) still receives
the event and decides what to ignore:

| Flag | Meaning |
|------|---------|
| `SKOLLA_INPUT_UI_POINTER` | pointer/touch on UI, or a drag that started there |
| `SKOLLA_INPUT_UI_TEXT`    | typing into a focused text field |
| `SKOLLA_INPUT_UI_HANDLED` | the UI acted on it (activated, scrolled, moved focus) |

* A release carries exactly its press's flags (per key, button, finger), so
  ignoring any mask never leaves something held. A key held when a text field
  gains focus is still released to the game.
* While typing, F1-F12 and Ctrl/Alt/Skolla shortcuts other than the editing ones
  stay unflagged. Escape leaves the field; so does clicking outside the UI.
* The UI occupies a point if the element there, or an ancestor, is visible
  (background, border, decorator, image) or interactive (form control, button,
  bound listener, scrollable, draggable, `tab-index: auto`). Transparent
  full-screen bodies, layout wrappers and plain text let input through.
  `skolla-pointer="block"` or `"pass"` overrides this.
* Only fingers that start on the UI are forwarded to RmlUi, so a second finger
  on the game does not disturb a UI gesture.
* Hosts learn the current hover and focus from `SKOLLA_CMD_UI_STATE`
  (`SKOLLA_UI_POINTER_OVER`, `SKOLLA_UI_TEXT_FOCUS`, `SKOLLA_UI_NAV_FOCUS`); C++
  code from `ui_input_state()` and `get_ui_focused_element_id()`.
* Every document has a default font size (12px, RmlUi's own initial value), so
  text renders without any `font-*` property.

**Gamepad.** It drives the UI only while a menu has focus: the focused element
has `tab-index: auto`, or the focused document contains an `autofocus` element.
A HUD without either never takes the gamepad.

* D-pad and left stick move between `tab-index: auto` elements (RCSS `nav-*`
  and widgets first, then spatially), repeating while held. A activates. B
  leaves a text field; otherwise it reaches the game unflagged, so closing a
  menu is the game's decision.
* A stick deflected before a menu opened stays the game's until centred, and
  centred values are never flagged, so a filtering game always sees the return.
* Clicking outside the UI hands keyboard and gamepad back to the game until the
  UI is clicked again or focus changes.

**Rendering through the C-ABI alone:**

* Size: send `SKOLLA_INPUT_VIEWPORT` at startup and on resize (it overrides the
  scene's `ui_viewport`); `SKOLLA_CMD_UI_VIEWPORT` reports the size in use.
* Textures: `SKOLLA_CMD_CREATE_TEXTURE` carries engine-generated pixels (the font
  atlas); images arrive as `SKOLLA_CMD_REGISTER_ASSET`. Both are announced by the
  first frame that draws them. Everything is premultiplied alpha.
* Clipping: rectangles come as scissors; transformed or rounded containers are
  clipped on the CPU, so no stencil is needed. Under 3D transforms positions are
  perspective-correct but texture coordinates are interpolated affinely.

## Skeletal Animation

* Bone matrices and clip tracks follow the skeleton's authoring order, even
  though ozz stores joints depth-first. A programmatic clip for a skeleton that
  is not listed depth-first must set `AnimationClipDesc::skeleton_id`.
  Saved `.ozz` skeletons keep the order in a trailing block plain ozz ignores.
* A `.ozz` skeleton from an offline tool is depth-first, which may differ from
  the mesh's bone array. Give the mesh order as a text file of joint names:
  `skeleton hero hero.ozz hero_bones.txt`.
* `.ozz` files are validated on load (ozz itself does not): truncation, headers,
  joint hierarchy, rest poses and the compressed key data, so a damaged file is
  rejected rather than read out of bounds.
* Rigs are evaluated on up to 3 worker threads plus the simulation thread once
  a frame has at least 1024 joints.

## C-ABI v2 Memory Layout Reference

All structs are POD, fixed-width types only, pinned by compile-time assertions
in `include/skolla_engine/` (valid in both C++20 and strict ISO C11).

| Struct                  | Size (64-bit) | Alignment | Channel   | Notes |
|-------------------------|---------------|-----------|-----------|-------|
| `SkollaEngineConfig`      | 40 B          | 8 B       | lifecycle | `3 * sizeof(void*) + 16`, zero padding |
| `SkollaRenderTransform`   | 64 B          | 16 B      | hot state | 1 full cache line; includes `render_handle`, `bone_offset`, `bone_count` |
| `SkollaRenderBatch`       | 16 B          | 16 B      | hot state | Contiguous slice per `(asset_id, cast_shadows, skinned)`; its bones are contiguous too |
| `SkollaBoneMatrix`        | 64 B          | 16 B      | animation | Column-major mat4 (Phase 4 ozz-animation) |
| `SkollaUIVertex`          | 20 B          | 4 B       | UI        | RmlUi screen-space vertex (Phase 4) |
| `SkollaUIDrawCommand`     | 28 B          | 4 B       | UI        | RmlUi indexed draw batch + scissor (Phase 4) |
| `SkollaCommand`           | 16 B          | 4 B       | durable   | Lifecycle, arena offset (URI, texture pixels), packed haptic, UI change |
| `SkollaFrameSnapshot`     | 104 B         | 8 B       | per-frame | `8 * sizeof(void*) + 40`, pointers grouped first, zero padding |
| `SkollaInputEvent`        | 32 B          | 16 B      | input     | Batched SPSC `InputQueue` (2048 slots) |
| `SkollaPoseEvent`         | 48 B          | 16 B      | XR poses  | Batched SPSC `PoseQueue` (512 slots) |

## Threading Model

| Call                        | Thread                           | Blocking |
|-----------------------------|----------------------------------|----------|
| `skolla_engine_create/destroy`| any (e.g. a loader thread); not racing other calls on the same engine | loads the project synchronously |
| `skolla_engine_push_input`    | any single input producer thread | never (lock-free batch; drop + `SKOLLA_ERR_QUEUE_FULL` on overflow) |
| `skolla_engine_push_poses`    | any single pose producer thread  | never (lock-free batch; drop + `SKOLLA_ERR_QUEUE_FULL` on overflow) |
| `skolla_engine_step`          | simulation thread                | no (concurrent with push_* and swap_and_poll) |
| `skolla_engine_swap_and_poll` | host render / poll thread        | never (wait-free mailbox swap + durable command drain) |

## Zero-Mistake Zones (Enforced)

1. **No per-entity FFI** — the shared library exports **strictly** the 6 C-ABI
   symbols (enforced via `-fvisibility=hidden`, linker version script /
   exported-symbols list, `EnTT` linked `PRIVATE`, and a CTest `nm` check). All
   per-frame render data crosses in one `skolla_engine_swap_and_poll` call.
2. **Wait-free frame path** — triple-buffered state snapshots, wait-free
   durable command channel, and cache-line-padded batched SPSC queues (verified
   clean under ThreadSanitizer and AddressSanitizer/UBSan).
3. **WASM batch rule (Phase 3)** — bulk linear-memory sync, single
   `wasm_system_update(dt, count)` call per system, bulk read-back. Fixed-step
   systems receive every input/pose event exactly once, whatever the number of
   ticks per step. Every guest call runs under a deterministic budget, and AOT
   modules load only when built by `tools/skolla_aotc.py`.
4. **Zero asset stalls** — engine emits `SKOLLA_CMD_REGISTER_ASSET` and never
   waits on host async loading.

## Runtime Loading (Interpreted Mode)

To load a scene or WASM systems while running, the host creates **another
engine** for that project folder and steps/polls it beside the ones already
running. Engines share no simulation state.

Loading a further scene into a running engine (C++ `load_scene_file`) adds to
it, transactionally: skeletons, UI documents and WASM systems are kept, running
systems keep their guest memory, and new systems may be ordered `after` them. A
module already loaded under the same name is skipped; a different one with that
name fails the load.

* `skolla_engine_create` may run on a loader thread; other engines keep stepping.
  Nothing is published until the new engine's first step, which delivers its
  `REGISTER_ASSET` and `INSTANTIATE` commands.
* Asset ids and render handles are **per engine**: the host keys them by
  `(engine, id)`.
* Each engine's messages go to its own `log_callback`/`log_user_data`. A project
  that fails to load yields an empty engine and at least one error-level message
  during `skolla_engine_create`; one that loads reports none. A missing
  `skolla_scene.txt` is only a warning.
* Load-time guest code (start function, constructors, `wasm_system_init`) runs
  under the instruction budget, so a broken project cannot hang the loader.
* Unity: `SkollaHost.LoadAsync(projectRoot, ...)`, check `LoadFailed`, then call
  `Frame()` on every host, each with its own `SkollaInstancedRenderer`.

## WASM Toolchain

| Mode        | Build a system                                                        | Budget counts                    |
|-------------|------------------------------------------------------------------------|----------------------------------|
| Interpreted | `clang --target=wasm32 -O2 -nostdlib -Wl,--no-entry -Iinclude -Isrc sys.c -o sys.wasm` | instructions                     |
| Compiled    | `python3 tools/skolla_aotc.py sys.wasm` (or `just aot sys.wasm`)          | loop iterations + function calls |

`tests/guest/c_system.c` is a complete example system.

`wamrc` must match the embedded WAMR (2.4.6). Install the official binary
(Linux x86_64; macOS and Windows archives are on the same release page):

```sh
curl -LO https://github.com/bytecodealliance/wasm-micro-runtime/releases/download/WAMR-2.4.6/wamrc-2.4.6-x86_64-ubuntu-22.04.tar.gz
echo "e80b2bae235264dd6f30c03b36b85d308de0433a3e8b5c6e3b646b337af923ff  wamrc-2.4.6-x86_64-ubuntu-22.04.tar.gz" | sha256sum -c
tar -xzf wamrc-2.4.6-x86_64-ubuntu-22.04.tar.gz && install -m 755 wamrc ~/.local/bin/
```

For another CPU pass wamrc options after `--`, e.g.
`python3 tools/skolla_aotc.py sys.wasm -- --target=aarch64`.

CTest runs the AOT suite when `wamrc` and Python 3 are found, and the C guest
test when a wasm-capable clang is found (`-DSKOLLA_WASM_CLANG=...`; `just`
passes Unity's bundled clang).

## Phase Status

| Phase | Scope                                                                                      | Status |
|-------|--------------------------------------------------------------------------------------------|--------|
| 1     | C-ABI v2, triple-buffer snapshots, durable cmd channel, SPSC input/pose queues, cycle-safe O(1) hierarchy, pre-batched flattening, transactional scene loader, ASan/TSan tests | done |
| 2     | Jolt Physics (PRIVATE static, deterministic), fixed 60 Hz accumulator + TRS alpha render interpolation, EnTT<->Jolt two-way sync, optional dedicated SimulationWorker thread | done |
| 3     | WASM runtime (WAMR `v2.4.6` PRIVATE static, Fast Interpreter + AOT, zero HW signal handlers), component-dependency graph (baked `skolla_systems.graph` + runtime fallback), bulk linear-memory gather/scatter sync & command read-back | done |
| 4     | RmlUi (`6.2` PRIVATE static, custom RenderInterface -> `FrameBuffer::ui_*`, embedded 8x8 bitmap FontEngine, canonical KB/mouse/scroll/touch/TEXT input) + ozz-animation (`0.16.0` PRIVATE static, multi-layer blending, `SkollaBoneMatrix`, `bone_offset`/`bone_count`/`SKOLLA_RENDER_SKINNED`) | done |
| 5     | Unity reference binding (ABI v2 validation, log routing, zero-GC NativeArray, Burst parallel RH->LH packer, pre-batched `RenderMeshInstanced`) | reference done |
