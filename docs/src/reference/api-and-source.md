# Public C-ABI & Source Map

A concise top-to-bottom map of every module in `include/`, `src/`, `bindings/`, `cli/`, and `tools/`.

---

## Public Headers (`include/skolla_engine/`)

| File | Key Types & Exports |
|---|---|
| `skolla_engine_c_api.h` | `SKOLLA_ENGINE_ABI_VERSION` (`3u`), `SkollaResult`, `SkollaLogLevel`, `SkollaLogCallback`, `SkollaEngineConfig`, `SkollaRenderTransform` (64 B), `SkollaRenderBatch` (16 B), `SkollaCameraState` (48 B), `SkollaBoneMatrix` (64 B), `SkollaUIVertex` (20 B), `SkollaUIDrawCommand` (28 B), `SkollaCommand` (16 B), `SkollaFrameSnapshot`, and the **6 exported `SKOLLA_API` functions** |
| `skolla_input_event.h` | `SkollaInputDeviceType`, `SkollaInputUIFlags`, `SkollaMouseMotion`, `SkollaInputAction`, `SkollaInputModifier`, `SkollaKeyCode` (USB HID 0x07), `SkollaMouseButton`, `SkollaGamepadButton`/`Axis`, `SkollaVRButton`/`Axis`, `SkollaInputEvent` (32 B) |
| `skolla_pose_event.h` | `SkollaPoseSlot`, `SkollaPoseFlags`, `SkollaPoseEvent` (48 B) |

---

## Engine Core (`src/`)

### `src/api/` — C-ABI Boundary Shim
- `skolla_engine_c_api.cpp` — Implements the 6 `noexcept` `SKOLLA_API` functions, validates ABI version/struct sizes/strides, routes logs to engine sinks, and catches all C++ exceptions into `SkollaResult`.
- `skolla_engine.map` / `skolla_engine.exp` — Linker export lists for Linux/Unix and macOS/iOS enforcing strictly 6 global symbols.

### `src/core/` — Simulation Core & Concurrency
- `engine.h` / `engine.cpp` — `SkollaEngine` orchestrating input drain, RmlUi routing, variable/fixed WASM systems, hierarchy propagation, Jolt fixed accumulator, render pose interpolation, ozz evaluation, batch flattening, and snapshot commit.
- `snapshot_manager.h` / `snapshot_manager.cpp` — Wait-free triple-buffered `FrameBuffer` rotation + ABA-free durable `CommandChunk` channel with SPSC chunk recycling.
- `input_queue.h` — Cache-line-padded lock-free batched `SpscQueue<T, Capacity>` (`InputQueue` = 2048, `PoseQueue` = 512).
- `scene_loader.h` / `scene_loader.cpp` — Locale-independent, BOM-aware, transactional plain-text `skolla_scene.txt` loader.
- `simulation_worker.h` / `simulation_worker.cpp` — Optional 60 Hz dedicated simulation worker thread (`SKOLLA_CONFIG_ASYNC_SIM_THREAD`).
- `worker_pool.h` / `worker_pool.cpp` — Ref-counted process-wide fork/join pool (up to 3 threads; inline fallback on WebGL).
- `math.h` — Dependency-free RH Y-up `Vec3`, `Quat`, `TRS`, `compose`, `inverse_compose`, `trs_lerp`.
- `log.h` / `log.cpp` — Thread-safe reference-counted per-engine `ScopedSink`, `SinkContext`, and re-entrancy-safe `emit` / `emit_to`.
- `demo_systems.h` / `demo_systems.cpp` — Lightweight built-in `DemoWave` and `DemoOrbit` C++ systems.

### `src/ecs/` — EnTT Components & Hierarchy
- `components.h` — ECS components, `ScriptData` (64 B), and narrow physics dirty-tracking tags.
- `hierarchy.h` / `hierarchy.cpp` — Cycle-safe `attach_child` / `detach_child`, `O(1)` `RootTag` iterative DFS transform propagation, `update_moved_body_subtrees`, and `build_render_poses` interpolation.

### `src/physics/` — Jolt Physics Backend
- `physics_world.h` / `physics_world.cpp` — pImpl-encapsulated deterministic Jolt `v5.7.0` world, `SkollaTempAllocator`, shape cache, `MutableCompoundShape` compound parts, `SkollaCarrierGroupFilter`, `SkollaSleepListener`, CCD, and EnTT <-> Jolt sync.

### `src/wasm/` — WAMR Runtime & Scheduler
- `wasm_abi.h` — Shared C11/C++20 linear-memory ABI (`SKOLLA_WASM_ABI_VERSION = 2u`), component slice structs, `SkollaWasmSystemDesc` (96 B), `SkollaWasmFrameContext` (96 B), `SkollaWasmUiEvent` (48 B), and `SkollaWasmCommand` (64 B).
- `wasm_runtime.h` / `wasm_runtime.cpp` — pImpl-encapsulated WAMR `v2.4.6` host (Fast Interpreter + AOT), bulk gather/scatter, `memory.grow` / guest-alloc arenas, trap containment, instruction/fuel budgets, and transactional `adopt()`.
- `dependency_graph.h` / `dependency_graph.cpp` — R/W and W/W hazard detector, deterministic wave scheduler, and `skolla_systems.graph` parser/serializer.

### `src/ui/` — Headless RmlUi Backend
- `ui_system.h` / `ui_system.cpp` — pImpl-encapsulated RmlUi `6.2`, custom `RenderInterface`, embedded 8x8 bitmap font engine, CPU clip masks, gamepad navigation, and non-swallowing `ui_flags` input router.

### `src/animation/` — ozz-animation Backend
- `animation_system.h` / `animation_system.cpp` — pImpl-encapsulated ozz `0.16.0` loader, authoring-order joint mapping, multi-layer blending, and two-phase batch-aligned parallel rig evaluation.
- `ozz_validate.h` / `ozz_validate.cpp` — Archive and compressed keyframe bounds validator for untrusted `.ozz` files.

---

## Tooling & Host Bindings

| Directory | Contents |
|---|---|
| `bindings/unity/` | Generic Unity 6 C# host (`SkollaHost`, Burst `SkollaInstancedRenderer`, `SkollaGlbLoader`, `SkollaUIRenderer`, `SkollaAudioPlayer`, `SkollaInputForwarder`, `SkollaUnityDemo`) |
| `bindings/godot/` | Generic Godot 4 C# host (`SkollaHost`, `SkollaGodotRenderer`, `SkollaGodotAssetLoader`, `SkollaGodotUIRenderer`, `SkollaGodotAudioPlayer`, `SkollaGodotInputForwarder`, `SkollaGodotRunner`) |
| `cli/` | Zero-dependency Rust CLI (`skolla new`, `validate`, `build-dir`, `serve`) |
| `tools/skolla_aotc.py` | Safe WAMR AOT compiler wrapper (bounds checks + `skolla.fuel` injection + `skolla.aot` marker) |
| `cmake/` | `merge_static.cmake`, `cmake/wamr/`, `cmake/ozz/` build integration scripts |
