# Engine Architecture & Design Philosophy

The Skolla Engine is a **passive, headless C++20 simulation library**. It creates no OS window, owns no GPU context, runs no OS event loop, and never queries scene state back from the host engine.

---

## Bootstrap & Ownership

The **host game engine** (Unity, Godot, Unreal, or a custom C/C++ harness) owns the process, window, swapchain, audio device, and frame loop:

```text
User launches app
  -> Host engine boots (window, GPU, audio, input stack)
  -> Host calls skolla_engine_create(&config)
       Interpreted Mode (is_compiled_mode = 0):
         Loads <project_root>/skolla_scene.txt, .wasm modules, .rml UI, .ozz rigs
       Compiled Mode (is_compiled_mode = 1):
         Prefers precompiled .aot modules beside .wasm (falls back to .wasm if unusable)
  -> Per frame:
       1. Host translates native input/XR poses ->
            skolla_engine_push_input(...)
            skolla_engine_push_poses(...)
       2. Simulation advances ->
            skolla_engine_step(dt)   (main thread OR internal SimulationWorker)
       3. Host reads the single per-frame snapshot ->
            skolla_engine_swap_and_poll(&snapshot)
       4. Host processes durable commands (asset loads, audio, haptics, host actions)
       5. Host submits GPU instanced render batches + UI overlay + camera pose
  -> Shutdown:
       skolla_engine_destroy(engine)
```

---

## Encapsulated Subsystems

Every third-party C++ dependency is linked **strictly `PRIVATE`**, compiled with hidden symbol visibility, and isolated behind pImpl boundaries so no third-party header ever leaks across subsystem boundaries or the public C-ABI:

| Subsystem | Backend | Version | Encapsulation |
|---|---|---|---|
| **ECS** | EnTT | `v3.15.0` | Internal to `skolla_engine_core`; zero symbols exported |
| **Physics** | Jolt Physics | `v5.7.0` | pImpl inside `src/physics/physics_world.cpp`; `CROSS_PLATFORM_DETERMINISTIC=ON` |
| **WASM Runtime** | WAMR (`wasm-micro-runtime`) | `WAMR-2.4.6` | pImpl inside `src/wasm/wasm_runtime.cpp`; Fast Interpreter + AOT; zero HW signal handlers |
| **UI Layout & DOM** | RmlUi | `6.2` | pImpl inside `src/ui/ui_system.cpp`; custom `RenderInterface` + embedded 8x8 font engine |
| **Skeletal Animation** | ozz-animation | `0.16.0` | pImpl inside `src/animation/animation_system.cpp` + binary archive validator |

---

## Canonical Coordinate System

All transforms, physics bodies, cameras, and 6DOF XR poses inside the engine use a single canonical space:

- **Handedness**: Right-handed
- **Up axis**: `+Y`
- **Forward axis**: `-Z`
- **Units**: Meters (`1.0f = 1 m`)
- **Rotations**: Counter-clockwise positive, Hamilton unit quaternions `(qx, qy, qz, qw)`

This matches **Jolt Physics**, **glTF 2.0**, **ozz-animation**, and **Godot 4** natively. Left-handed hosts (**Unity**, **Unreal**) perform a Z-mirror conversion at their boundary:

```text
RH -> LH position:   ( px,  py, -pz)
RH -> LH quaternion: (-qx, -qy,  qz, qw)
RH -> LH scale:      ( sx,  sy,  sz)
```

---

## Inside `skolla_engine_step(dt)`

Each simulation step executes a clean, deterministic pipeline:

```text
1. Validate dt (reject NaN/Inf/negative; clamp spikes to 0.25 s; apply time_scale)
2. Bulk-drain lock-free SPSC InputQueue & PoseQueue
3. Route inputs through RmlUi (writes SkollaInputEvent::ui_flags; never swallows input)
4. Run variable-step gameplay systems (WASM variable waves + demo systems)
5. Propagate hierarchy transforms (O(1) RootTag iterative DFS)
6. Fixed-timestep accumulator (60 Hz default, double-precision):
     while (accumulator >= fixed_dt):
       a. Snapshot PrevWorldTransform / PrevLocalTransform for interpolation
       b. Run fixed-step WASM systems (delivering each input/pose event exactly once)
       c. Sync EnTT -> Jolt (spawns, compounds, teleports, MoveKinematic)
       d. Step Jolt Physics
       e. Sync awake/just-slept Jolt bodies -> EnTT & propagate moved subtrees
       f. Run optional C++ fixed-step callback
7. Build interpolated RenderPose using alpha = accumulator / fixed_dt
8. Advance & evaluate ozz-animation rigs (parallelized on WorkerPool when >= 1024 joints)
9. Update & render RmlUi into FrameBuffer::ui_vertices / ui_indices / ui_commands
10. Flatten visible renderables into contiguous SkollaRenderBatch slices
11. Commit FrameBuffer + stamped CommandChunk to triple-buffer mailbox (wait-free)
```

---

## Multi-Engine & Runtime Loading

Engines are completely independent instances with no shared simulation state:

- To load another game or scene concurrently in Interpreted Mode, the host creates **another engine** via `skolla_engine_create()` (safe on a background loader thread) and steps/polls it alongside existing engines.
- Render handles and asset IDs are **per engine**; hosts key resources by `(engine, id)`.
- Each engine routes diagnostics to its own `log_callback` / `log_user_data`.
- Internally, `load_scene_file()` is also **additive and transactional**: loading an additional scene into an existing engine keeps running WASM instances and their guest memory intact, rolling back cleanly if any line or asset fails validation.

---

## Enforced "Zero-Mistake Zones"

1. **No per-entity FFI**: Strictly 6 exported C symbols, enforced by linker version scripts (`src/api/skolla_engine.map`, `src/api/skolla_engine.exp`) and an automated `nm` CTest check (`exported_symbols`).
2. **Wait-free frame path**: Triple-buffered state snapshots, atomic durable command chain, and cache-line-padded SPSC queues — verified clean under ThreadSanitizer and AddressSanitizer/UBSan.
3. **WASM batch rule**: Zero per-entity host calls; bulk linear-memory gather/scatter + single `wasm_system_update(dt, count)` call per system under deterministic instruction/fuel budgets.
4. **Zero asset stalls**: The engine emits `SKOLLA_CMD_REGISTER_ASSET` and never blocks waiting for host GPU/disk I/O.
