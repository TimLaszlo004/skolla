# Skolla-Game Engine: Architecture & Implementation Plan

> **Document Purpose:** This is the authoritative technical specification and phased implementation plan for the Skolla-Game Engine (C-ABI v2). Every architectural boundary, coordinate convention, memory layout, and concurrency constraint is explicitly defined here.

---

## 1. Project Overview & Core Philosophy

The **Skolla-Game Engine** is a headless, data-oriented C++20 simulation library that decouples game logic, physics, UI layout, animation evaluation, and state management from rendering engines. It exposes a **strict, flat, versioned C-ABI boundary** so that any host game engine (Unity, Godot, Unreal) owns the OS process/window/camera and acts purely as a high-speed GPU rasterizer, async asset streamer, and thin raw input/pose forwarder.

### Key Architectural Pillars

1. **Host-Owned Lifecycle & Strict One-Way Data Flow:** The host engine boots the process, owns the window/camera/frame loop, and wakes the Skolla via `skolla_engine_create()`. Data flows strictly one way: `Raw Input + 6DOF Poses + WASM Systems -> Skolla (Headless Simulation) -> Host Game Engine (Render & Haptics)`. The Skolla must **never** query scene state back from the host.
2. **Dual Execution Modes:**
   * **Interpreted Mode:** Dynamic loading of `.wasm` gameplay systems, hierarchy scene files, `.rml`/`.rcss` UI files, and `.glb` 3D asset references placed next to a generic host engine runner, **while the host is already running** (not only at startup). Each loaded project is its own engine instance (`skolla_engine_create`), stepped, polled and logged independently of the others; no extra C-ABI entry point is needed.
   * **Compiled Mode:** Pre-compiled/AOT WASM modules (or natively compiled C++ systems) and precalculated component-access optimization tables baked directly into the final build.
3. **Engine-Agnostic Determinism & Canonical Space:** Physics (Jolt), UI layout (RmlUi), and skeletal animation (ozz-animation) execute entirely inside the Skolla in **Canonical Right-Handed, Y-Up, Meter space** (forward `-Z`, CCW positive rotation — matching Jolt, glTF 2.0, ozz, and Godot). Left-handed hosts (Unity, Unreal) perform the trivial Z-mirror conversion at their render/pose boundary.

---

## 2. Technology Stack & Dependencies

**Language:** C++20 (strictly enforced); public headers strictly ISO C11 compatible.\
**Build System:** CMake 3.24+ using `FetchContent`, `-fvisibility=hidden`, explicit `SKOLLA_API` exports (only the 6 C-ABI symbols exported), and `PRIVATE` third-party dependencies so hosts never inherit internal C++ headers.

| Subsystem | Library | Rationale |
| :--- | :--- | :--- |
| **ECS Core** | `EnTT` | Header-only, cache-friendly sparse-set storage, O(1) tag/component operations. |
| **Physics** | `Jolt Physics` | High-performance, deterministic-capable, headless C++ physics engine (RH Y-up). |
| **UI Layout** | `RmlUi` | HTML/CSS3 Flexbox-like UI outputting raw 2D vertices, indices, and scissor rects. |
| **Animation** | `ozz-animation` | Lightweight C++ runtime for skeletal pose evaluation, blending, and bone matrices. |
| **Scripting** | `WAMR` or `Wasmtime` | Embeddable WebAssembly runtime supporting JIT (Interpreted) and AOT (Compiled) modes. |
| **Asset Format** | `glTF 2.0 / .glb` | Standard interchange format for meshes, PBR materials, rigs, and animations (async host load). |

---

## 3. Repository & Directory Structure

```text
skolla/
├── CMakeLists.txt                  # Root declarative build (FetchContent, hidden visibility)
├── include/
│   └── skolla_engine/
│       ├── skolla_engine_c_api.h     # PUBLIC C-ABI v2 header (6 exported symbols, POD structs)
│       ├── skolla_input_event.h      # Canonical 32-byte input schema (KB/Mouse/Gamepad/Touch/VR/Text)
│       └── skolla_pose_event.h       # Canonical 48-byte 6DOF XR/tracker pose schema
├── src/
│   ├── core/                       # SkollaEngine, triple-buffer snapshots, durable cmd channel, SPSC rings, logger, math, scene loader
│   ├── ecs/                        # EnTT components (RootTag), cycle-safe O(1) hierarchy propagation
│   ├── physics/                    # Phase 2: Jolt Physics + fixed-timestep interpolation
│   ├── animation/                  # Phase 4: ozz-animation evaluation & bone matrix flattening
│   ├── ui/                         # Phase 4: RmlUi backend generating flat vertex/index buffers
│   ├── wasm/                       # Phase 3: WASM runtime host, bulk linear-memory sync
│   └── api/                        # Implementation of the 6 exported C-ABI functions
├── bindings/
│   └── unity/                      # Reference C# wrapper (zero-GC NativeArray + Burst parallel RH->LH packer)
├── tests/                          # Pure ISO C11 ABI check + unit, regression & TSan concurrency suite
├── demo/                           # Cross-platform mock-host terminal demo
└── docs/
    ├── architecture.md             # Diagrams, ownership, input/pose contract, memory alignment
    └── function_reference.md       # File-by-file symbol walkthrough
```

---

## 4. Critical Performance & Safety Points (Zero-Mistake Zones)

### 4.1. No Per-Entity FFI Calls & Pre-Batched Transforms

* **NEVER** expose per-entity getters/setters across the C-ABI.
* **MUST** expose a single per-frame read sync point: `skolla_engine_swap_and_poll(engine, &out_snapshot)`.
* The engine groups visible `SkollaRenderTransform` records contiguously by `(asset_id, cast_shadows)` and emits `SkollaRenderBatch` slice descriptors so hosts render directly with zero per-entity hashing, zero intermediate copies, and zero per-frame GC allocations.

### 4.2. Triple-Buffered Wait-Free Snapshots & Durable Command Channel

* **State snapshots** (`transforms`, `batches`, `bone_matrices`, `ui_*`) use **3 buffers** (`Read`, `Mailbox`, `Write`) with atomic exchange on `Mailbox`. The simulation exclusively owns `Write` (safe to mutate/reallocate concurrently) while the host exclusively owns `Read`. Repeated polls without a step retain `Read` (never flip backward).
* **Lifecycle, asset, and haptic commands** travel on a **separate wait-free durable channel** (atomic single-producer chunk chain reversed to FIFO on host poll + SPSC chunk recycler). Commands are **never dropped** if `step()` runs multiple times before polling and **never replayed** if `swap_and_poll()` runs multiple times without a step.
* **Input and 6DOF pose queues** use cache-line-padded (`alignas(64)`) lock-free SPSC rings with bulk `memcpy` push/drain (one release store per batch).

### 4.3. Strict ABI Versioning, Alignment, and Error Codes

* Every struct crossing the C-ABI is POD with fixed-width types only (`uint32_t`, `uint64_t`, `int32_t`, `float`).
* `SkollaRenderTransform` is **64 bytes** (1 full CPU cache line, `alignas(16)`), carrying `render_handle`, `bone_offset`, and `bone_count`.
* `SkollaFrameSnapshot` groups all pointers before scalars for **zero implicit padding** on both 32-bit and 64-bit platforms.
* `skolla_engine_create` validates `abi_version` and `struct_size` via `SkollaEngineConfig` (which also accepts an optional thread-safe `SkollaLogCallback`). `push_input` and `push_poses` validate `event_stride`.
* All mutating C-ABI functions are `noexcept` and return explicit `SkollaResult` codes.

### 4.4. WASM Linear-Memory Batch Sync (Phase 3)

* **NEVER** invoke a WASM host function inside a per-entity loop.
* Because EnTT is a sparse-set ECS (not an archetype chunk ECS), Phase 3 will use a fast C++ gather/scatter scratch buffer (respecting each system's declared read-only vs read-write component masks to halve copy traffic) — or dedicated archetype storage if profiling warrants — to copy slices into WASM linear memory, invoke `wasm_system_update(dt, entity_count)` **once**, and bulk-read mutated slices + emitted commands.

### 4.5. Zero Main-Thread Asset Stalls

* Asset loading (`.glb`, textures) is asynchronous on the host side.
* The Skolla emits `SKOLLA_CMD_REGISTER_ASSET(asset_id, utf8_uri_offset)` and continues simulating without ever blocking.

---

## 5. Exact C-ABI v2 Data Contracts

Authoritative headers live in `include/skolla_engine/`:
* `skolla_engine_c_api.h` — `SKOLLA_ENGINE_ABI_VERSION` (`2u`), `SkollaResult`, `SkollaLogLevel`, `SkollaLogCallback`, `SkollaEngineConfig`, `SkollaRenderFlags`, `SkollaRenderTransform` (64 B), `SkollaRenderBatch` (16 B), `SkollaBoneMatrix` (64 B), `SkollaUIVertex` (20 B), `SkollaUIDrawCommand` (28 B), `SkollaCommandType` (`REGISTER_ASSET`, `UNREGISTER_ASSET`, `INSTANTIATE`, `DESTROY`, `HAPTIC`, `CREATE_TEXTURE`, `RELEASE_TEXTURE`, `UI_VIEWPORT`, `UI_STATE`), `SkollaUIStateFlags`, `SkollaHapticSlot`, `SkollaCommand` (16 B), `SkollaFrameSnapshot` (`8 * sizeof(void*) + 40`, zero padding), and the 6 exported entry points:
  * `SKOLLA_API void*      skolla_engine_create(const SkollaEngineConfig* config)`
  * `SKOLLA_API void       skolla_engine_destroy(void* engine)`
  * `SKOLLA_API SkollaResult skolla_engine_push_input(void* engine, const void* input_events, uint32_t count, uint32_t event_stride)`
  * `SKOLLA_API SkollaResult skolla_engine_push_poses(void* engine, const void* pose_events, uint32_t count, uint32_t event_stride)`
  * `SKOLLA_API SkollaResult skolla_engine_step(void* engine, float delta_time)`
  * `SKOLLA_API SkollaResult skolla_engine_swap_and_poll(void* engine, SkollaFrameSnapshot* out_snapshot)`
* `skolla_input_event.h` — `SkollaInputEvent` (32 B, 16 B aligned) with `device_instance_id`, canonical W3C-aligned gamepad/mouse/VR enums, multi-touch (`SKOLLA_INPUT_TOUCH`), UTF-32 text (`SKOLLA_INPUT_TEXT`), host window size (`SKOLLA_INPUT_VIEWPORT`), and engine-written `ui_flags` (`SkollaInputUIFlags`).
* `skolla_pose_event.h` — `SkollaPoseEvent` (48 B, 16 B aligned) with `device_instance_id`, `SkollaPoseSlot`, RH Y-up position/quaternion, and `SkollaPoseFlags`.

---

## 6. Code Documentation & Reviewability Standards

1. **Doxygen-Style Docblocks:** Every public struct, enum, class, and C-ABI entry point documents purpose, thread-safety guarantees, and memory ownership.
2. **Inline "Why" Comments:** Complex data-oriented patterns (triple-buffer mailbox exchange, durable command LIFO->FIFO reversal, cache-line padding, O(1) `RootTag` hierarchy) explain *why* the pattern was chosen.
3. **Static Assertions:** Compile-time `SKOLLA_STATIC_ASSERT` guards pin sizes and alignments across C++20 and ISO C11.
4. **No Silent Failures:** All errors route through `SkollaLogCallback` (or stderr) and return explicit `SkollaResult` error codes; exceptions never cross the C-ABI. Scene loading is transactional (full rollback on malformed input).

---

## 7. Phased Implementation Roadmap

### Phase 1: Foundation, C-ABI v2 & Concurrency Core (Done)

* Declarative CMake build with `FetchContent` for EnTT (`PRIVATE`), `-fvisibility=hidden`, and `SKOLLA_API` exports.
* Versioned C-ABI v2 (`skolla_engine_c_api.h`, `skolla_input_event.h`, `skolla_pose_event.h`), triple-buffered snapshots, durable command channel, cache-line-padded batched SPSC input & pose rings, cycle-safe O(1) `RootTag` hierarchy propagation, pre-batched `SkollaRenderBatch` flattening, transactional scene loader, and ASan/UBSan/TSan-verified test suite.

### Phase 2: Physics Integration (Jolt Physics — Done)

* Integrated Jolt Physics (`v5.7.0`, `CROSS_PLATFORM_DETERMINISTIC=ON`) via `FetchContent` as a strictly `PRIVATE` static dependency isolated behind pImpl in `src/physics/physics_world.cpp` (strictly 6 exported C-ABI symbols verified).
* Implemented double-precision fixed-timestep accumulator (`60 Hz` default) with `PrevWorldTransform` -> `WorldTransform` TRS interpolation by accumulator `alpha` during flattening (verified smooth at 120/144/240 Hz in synchronous mode, plus rigid hierarchy children on moving/rotating bodies and streak-free teleport). Changes made between fixed ticks are shown immediately; only in-tick changes are interpolated.
* Two-way internal sync: `EnTT (Kinematic/Spawn/Teleport) -> Jolt -> Fixed Step -> EnTT (Dynamic Transforms)` with automatic Jolt body cleanup on EnTT destroy and transactional physics directives in `scene_loader`. Dynamic bodies are simulated in world space; Static/Kinematic bodies follow their parent; destroying/moving a body or changing gravity wakes sleeping bodies.
* Solid Static colliders below a Dynamic body form its compound shape; Kinematic bodies and sensors there stay separate and never collide with it. Per-frame driven Kinematic bodies keep their true velocity at any host frame rate. Capacities are configurable per scene (`physics_limits`). Continuous collision detection is opt-in per Dynamic body (`ccd`).
* Platforms: shared library for desktop/Android; single static library (`__Internal`) for iOS and WebGL.
* Fixed ticks only visit bodies that can have changed (awake, just asleep, kinematic, carried); idle static and sleeping bodies cost nothing per tick without a fixed-step callback.
* Portability: x86 baseline is SSE4.2 (no AVX/AVX2); Release builds use LTO.
* Optional dedicated `SimulationWorker` thread (`SKOLLA_CONFIG_ASYNC_SIM_THREAD` via `SkollaEngineConfig::flags` or `start_sim_worker()`/`stop_sim_worker()`) driving simulation concurrently with host `swap_and_poll()`, verified clean under Debug, Release, ASan/UBSan, and TSan. The worker publishes at 60 Hz, so high-refresh hosts need synchronous mode for per-frame interpolation.

### Phase 3: WASM System Execution (Done)

* Embedded `WAMR` (`WAMR-2.4.6`, Fast Interpreter + AOT, reference types for LLVM 19+ toolchains, `WAMR_DISABLE_HW_BOUND_CHECK=1`; AOT modules are built and required to be built by `tools/skolla_aotc.py`; deterministic per-call instruction budgets, zero libc/WASI sandboxing, `WASM_RUNTIME_API_EXTERN=` hidden visibility) via `FetchContent` and `cmake/wamr/CMakeLists.txt` as a strictly `PRIVATE` static dependency isolated behind pImpl in `src/wasm/wasm_runtime.cpp` (strictly 6 exported C-ABI symbols verified; merges cleanly into `static/libskolla_engine.a` when `SKOLLA_BUILD_STATIC=ON`; clean stub when `SKOLLA_ENABLE_WASM=OFF` on Emscripten/WebGL).
* Defined pure ISO C11/C++20 POD linear-memory guest ABI (`src/wasm/wasm_abi.h`) and 64-byte `ScriptData` ECS component for zero-host-FFI bulk sync of `LocalTransform`, read-only `WorldTransform`, `Renderable`, `RigidBody` velocity, `ScriptData`, `SkollaInputEvent[]`, `SkollaPoseEvent[]`, and deferred `SkollaWasmCommand[]` + string arena.
* Implemented component-dependency graph (`src/wasm/dependency_graph.h/.cpp`): loads and strictly validates precalculated `skolla_systems.graph` tables (`wave`/`fixed_wave` stages; version, 1:1 system set, read/write mask parity, intra-wave conflict freedom, explicit `run_after`/`run_before` ordering) with automatic fallback to deterministic runtime DAG scheduling (cycle-checked, priority-ordered, conflict-free waves, disjoint `script_kind` optimization) plus offline `serialize_schedule()`.
* Implemented bulk linear-memory gather/scatter sync (scattering strictly `write_mask` slices only), single-call `wasm_system_update(dt, entity_count)` for both variable-rate and 60 Hz fixed-step WASM systems, trap containment + NaN sanitization, guest internal `memory.grow` pointer re-fetch safety, exactly-once input/pose delivery to fixed-step systems, zero steady-state heap allocations, transactional `wasm_system`/`wasm_graph`/`script` directives in `scene_loader` (a further scene adds its systems beside the running ones), and full Debug/Release/ASan/UBSan/TSan test coverage (`tests/test_phase3.cpp`).

### Phase 4: UI & Skeletal Animation (Done)

* Integrated `RmlUi` (`6.2`, `RMLUI_FONT_ENGINE=none`, strictly `PRIVATE` static `rmlui_core` with hidden visibility isolated behind pImpl in `src/ui/ui_system.cpp`; process-wide ref-counted & mutex-guarded singleton lifecycle safe across concurrent engines and `SimulationWorker`) with a custom `RenderInterface` writing straight into `FrameBuffer::ui_vertices`, `ui_indices`, and coalesced `ui_commands` (0xAABBGGRR color packing, scissor rects, CSS transforms, external texture `SKOLLA_CMD_REGISTER_ASSET`), an embedded zero-dependency 8x8 bitmap `FontEngineInterface` generating a 128x64 RGBA premultiplied glyph atlas across all platforms (desktop/Android/iOS/WebGL), and full canonical keyboard/mouse/scroll/touch/`SKOLLA_INPUT_TEXT` input translation.
* Integrated `ozz-animation` (`0.16.0`, strictly `PRIVATE` static `ozz_base`/`ozz_animation`/`ozz_animation_offline` via `cmake/ozz/CMakeLists.txt` with hidden visibility and the engine's SSE4.2 baseline, isolated behind pImpl in `src/animation/animation_system.cpp`) to load/save `.ozz` archives or build rigs/clips programmatically, evaluate single- and multi-layer blended poses (`SamplingJob`, `BlendingJob`, `LocalToModelJob`, rest/custom inverse-bind matrices) with zero steady-state heap allocations, append flattened column-major `SkollaBoneMatrix` arrays, separate skinned vs unskinned `SkollaRenderBatch` slices, and populate `SkollaRenderTransform::bone_offset` / `bone_count` / `SKOLLA_RENDER_SKINNED`.
* UI never filters input: events are tagged (`ui_flags`, releases matching their press) and hosts get hover/focus, viewport and texture commands, so the C-ABI alone can render and size the UI (see `docs/architecture.md`, "UI Contract").
* Bone matrices and clip tracks follow authoring joint order (optional mesh bone list per skeleton), rigs are evaluated in parallel above 1024 joints, scene loads are additive, and `.ozz` files are fully validated.
* The gamepad navigates menus (focus on a `tab-index: auto` or `autofocus` menu); HUDs never take it.
* Added transactional `skeleton`/`animation`/`ui_viewport`/`ui_document` scene directives in `scene_loader`, static-bundle merging (`SKOLLA_BUILD_STATIC=ON`), and full Debug/Release/ASan/UBSan/TSan + 6-symbol export verification (`tests/test_phase4.cpp`).

### Phase 5: Reference Host Binding (Unity — Reference Done)

* Zero-GC C# wrapper (`SkollaNative.cs`, `SkollaHost.cs`, `SkollaInstancedRenderer.cs`, `SkollaUnityDemo.cs`) validating ABI sizes, routing native logs to Unity console, converting canonical RH Y-Up -> Unity LH Y-Up inside a Burst `IJobParallelFor` writing to persistent 16-byte-aligned `NativeArray<Matrix4x4>`, and submitting pre-grouped `SkollaRenderBatch` slices via `Graphics.RenderMeshInstanced`.
* UI overlay drawing (`SkollaUIRenderer.cs`) and keyboard, text, mouse, touch and gamepad forwarding (`SkollaInputForwarder.cs`), verified in Editor Play mode, a Linux player and a WebGL player.
* Future: async `.glb` loading via `glTFast` triggered by `SKOLLA_CMD_REGISTER_ASSET`, plus XR pose & haptic forwarding.
