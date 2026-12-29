# Skolla-Game Engine — Top-to-Bottom Function Reference

A file-by-file walkthrough of `include/` and `src/` (C-ABI v2). For diagrams,
ownership, and threading contracts see `docs/architecture.md`.

---

## Public Headers (`include/skolla_engine/`)

### `skolla_engine_c_api.h` — C-ABI v2 Boundary

Strict ISO C11 / C++20 boundary exporting exactly **6 symbols** via `SKOLLA_API`
(`__declspec(dllexport)` on Windows, `visibility("default")` on POSIX; all
internal C++ symbols hidden).

* **Versioning & Diagnostics** — `SKOLLA_ENGINE_ABI_VERSION` (`2u`), `SkollaResult`
  (`SKOLLA_OK`, `SKOLLA_ERR_INVALID_ARGUMENT`, `SKOLLA_ERR_ABI_MISMATCH`,
  `SKOLLA_ERR_OUT_OF_MEMORY`, `SKOLLA_ERR_QUEUE_FULL`, `SKOLLA_ERR_INTERNAL`),
  `SkollaLogLevel`, `SkollaLogCallback`, `SkollaEngineConfigFlags`
  (`SKOLLA_CONFIG_NONE`, `SKOLLA_CONFIG_ASYNC_SIM_THREAD`), and `SkollaEngineConfig`
  (validates `abi_version`, `struct_size`, and `flags`; optional host log sink).
* **Hot-Path & Rendering Structs**
  * `SkollaRenderFlags` — `SKOLLA_RENDER_VISIBLE`, `SKOLLA_RENDER_DIRTY`,
    `SKOLLA_RENDER_CAST_SHADOWS`, `SKOLLA_RENDER_SKINNED`.
  * `SkollaRenderTransform` (64 B, 16 B aligned — 1 cache line) — RH Y-Up world
    position, unit quaternion, scale, `asset_id`, `flags`, `render_handle`,
    `bone_offset`, `bone_count`.
  * `SkollaRenderBatch` (16 B, 16 B aligned) — contiguous slice of `transforms`
    grouped by `(asset_id, cast_shadows, skinned)`.
  * `SkollaBoneMatrix` (64 B, 16 B aligned) — column-major mat4 (Phase 4).
  * `SkollaUIVertex` (20 B) & `SkollaUIDrawCommand` (28 B) — RmlUi overlay buffers
    (Phase 4).
* **Durable Command Structs**
  * `SkollaCommandType` — `REGISTER_ASSET`, `UNREGISTER_ASSET`, `INSTANTIATE`,
    `DESTROY`, `HAPTIC`, `CREATE_TEXTURE`, `RELEASE_TEXTURE`, `UI_VIEWPORT`,
    `UI_STATE`.
  * `SkollaUIStateFlags` — `POINTER_OVER`, `TEXT_FOCUS`.
  * `SkollaHapticSlot` — `LOW_FREQ`, `HIGH_FREQ`, `BOTH`.
  * `SkollaCommand` (16 B) — `type`, `handle_id`, `secondary_id` (asset id or
    packed `(slot << 16) | amplitude_u16`), `payload` (UTF-8 `string_arena`
    offset or haptic `duration_ms`).
* **`SkollaFrameSnapshot`** (`8 * sizeof(void*) + 40`, zero padding) — pointers
  grouped first (`transforms`, `batches`, `bone_matrices`, `ui_*`, `commands`,
  `string_arena`), monotonic `frame_index`, and matching element/byte counts.
* **The 6 Exported Entry Points** — `skolla_engine_create`, `skolla_engine_destroy`,
  `skolla_engine_push_input`, `skolla_engine_push_poses`, `skolla_engine_step`,
  `skolla_engine_swap_and_poll`.

### `skolla_input_event.h` — Canonical Raw Input Schema

* `SkollaInputDeviceType` (`KEYBOARD`, `MOUSE`, `GAMEPAD`, `TOUCH`, `VR`, `TEXT`,
  `VIEWPORT`), `SkollaInputUIFlags` (engine-written `ui_flags`), `SkollaMouseMotion`,
  `SkollaInputAction` (`RELEASE`, `PRESS`, `REPEAT`, `MOVE`, `SCROLL`),
  `SkollaInputModifier`, and canonical enums (`SkollaKeyCode` USB-HID aligned,
  `SkollaMouseButton`, W3C-aligned `SkollaGamepadButton`/`SkollaGamepadAxis`,
  `SkollaVRButton`/`SkollaVRAxis`).
* `SkollaInputEvent` (32 B, 16 B aligned) — includes `device_instance_id` for
  multi-gamepad, VR hand, and multi-touch finger separation.

### `skolla_pose_event.h` — Canonical 6DOF Pose Schema

* `SkollaPoseSlot` (`HEAD`, `LEFT_HAND`, `RIGHT_HAND`, `TRACKER`) and
  `SkollaPoseFlags` (`TRACKED`, `ESTIMATED`, `LOST`).
* `SkollaPoseEvent` (48 B, 16 B aligned) — `device_instance_id`, `pose_slot`,
  RH Y-Up position + unit quaternion, and tracking flags.

---

## Internal Core (`src/core/`)

### `log.h` / `log.cpp` — Process-Global Logger

* `ScopedSink(callback, user_data)` — RAII, reference-counted registration.
  `SkollaEngine` holds one, so a throwing constructor cannot leak it. Removing the
  last reference waits for calls running on other threads.
* `emit(...)` / `emit_to(cb, user_data, ...)` — stack-buffered formatting.
  Callbacks run without the logger mutex; a message logged from inside a
  callback goes to `stderr`. `emit_to` reports create-time ABI errors to
  `config->log_callback`.
* `SinkContext(engine_sink)` — routes this thread's messages to that engine
  (set by the C-ABI, the constructor/destructor and the sim worker);
  `ErrorsAsWarnings` — for load attempts that have a fallback.

### `math.h` — Dependency-Free RH Y-Up TRS Math

* `Vec3`, `cw_mul`, `lerp`, `Quat`, `quat_identity`, `quat_conjugate`,
  `quat_from_axis_angle`, `quat_mul`, `quat_normalize` (guards against zero,
  subnormal, `NaN`, and `Inf`), `quat_nlerp`, `quat_rotate`, `TRS`, `compose`,
  `inverse_compose`, and `trs_lerp`.

### `input_queue.h` — Cache-Line-Padded Batched Lock-Free SPSC Queue

* `SpscQueue<T, Capacity>` — power-of-two ring of trivially copyable elements
  with producer (`tail_`, `head_cache_`, `dropped_`), consumer (`head_`,
  `tail_cache_`), and `slots_` separated on distinct 64-byte cache lines.
* `try_push` / `try_pop` — single-item push/pop (zero wrap overhead).
* `try_push_batch` / `drain_batch` — bulk copy via at most two `memcpy` calls
  with a single `memory_order_release` store per batch.
* Instantiated as `InputQueue` (`2048` events) and `PoseQueue` (`512` poses).

### `snapshot_manager.h` / `snapshot_manager.cpp` — Triple Buffer & Durable Commands

* `FrameBuffer::clear()` — clears state vectors while keeping warmed capacity.
* `begin_write()` — returns simulation-owned `buffers_[write_idx_]` cleared.
* `push_command(cmd)` / `push_register_asset(id, uri)` /
  `push_create_texture(id, w, h, rgba)` — appends to a lazily
  acquired/recycled `CommandChunk` (zero allocations on command-free frames).
* `commit_write(frame_index)` — populates snapshot pointers, stamps
  `frame_index` on any non-empty `CommandChunk` and pushes it onto atomic
  `pending_cmd_head_` (ABA-free single producer), then atomically exchanges
  `write_idx_ | kDirtyBit` into `mailbox_`.
* `poll(out)` — swaps `read_idx_` with `mailbox_` only when `kDirtyBit` is set
  (never flips backward), steals `pending_cmd_head_`, reverses LIFO->FIFO into
  a host-owned pending queue, releases only chunks with
  `chunk->frame_index <= read_frame`, patches arena offsets,
  recycles chunks via an SPSC ring, and fills `*out`.

### `demo_systems.h` / `demo_systems.cpp` — Phase 1 Placeholder Gameplay

* `update_wave_system` — tracks held canonical `SkollaKeyCode` keys from
  `PRESS`/`RELEASE` edge events (ignoring events the UI used), integrates wave `phase += travel_speed * dt`
  incrementally (continuous across speed changes), updates `DemoWave` Y.
* `update_orbit_system` — advances wrapped `DemoOrbit` angles in local space.

### `scene_loader.h` / `scene_loader.cpp` — Transactional Scene Loader

* `parse_u32` uses `std::from_chars`; `parse_float` uses a classic-locale
  stream plus a character filter and `std::isfinite` (floating-point
  `std::from_chars` is missing from older libc++). Both are immune to
  comma-decimal host locales and reject overflow and trailing garbage.
  `parse_float` also rejects nonzero values below the normal float range.
* `load_scene_file(engine, path)` — opens paths via UTF-8
  `std::filesystem::path`, strips UTF-8 BOM (`EF BB BF`) on line 1, parses and
  validates the entire file into staging vectors first, and commits only if
  every line is valid (clean rollback on any error).

### `worker_pool.h` / `worker_pool.cpp` — Fork/Join Pool

* `WorkerPool::acquire()` — process-wide pool of up to 3 threads, joined when the
  last owner releases it; null without threads.
* `try_run(count, grain, fn, context)` — allocation-free parallel for; returns
  false if another engine is using the pool.

### `simulation_worker.h` / `simulation_worker.cpp` — Dedicated Simulation Thread

* `SimulationWorker` — optional worker thread pacing `SkollaEngine`'s internal
  step loop at a target frequency via `steady_clock` + condition variable,
  stopping and joining cleanly before teardown.

### `engine.h` / `engine.cpp` — `SkollaEngine` Simulation Core

* `SkollaEngine(config)` / `~SkollaEngine()` — registers/clears host log callback,
  wires `on_destroy<PhysicsBodyHandle>()` for automatic Jolt body cleanup,
  loads `<project_root>/skolla_scene.txt` if present, and starts `SimulationWorker`
  when `SKOLLA_CONFIG_ASYNC_SIM_THREAD` is set. Destruction stops `sim_worker_`
  first, then destroys `registry_` before `physics_world_`, and releases
  `log_sink_` last.
* `push_input` / `push_poses` — batch-stages into lock-free SPSC rings and
  updates atomic counters; returns `SKOLLA_ERR_QUEUE_FULL` on overflow.
* `step(delta_time)` — rejects calls while the async worker is running, rejects
  `NaN`/`Inf`/negative `dt`, clamps spikes to `0.25s`, drains input & pose
  rings, runs systems, propagates hierarchy, executes the double-precision
  fixed-timestep accumulator (`60 Hz` default) driving `EnTT <-> Jolt` two-way
  sync, builds interpolated `RenderPose`s, flattens visible renderables into
  deterministic `SkollaRenderBatch` slices, and commits to `SnapshotManager`.
* `swap_and_poll(out)` — acquires latest snapshot and drains durable commands.
* Internal authoring, physics & WASM API: `create_entity`, `attach`, `detach`,
  `destroy_entity`, `set_local_transform`, `register_asset`, `unregister_asset`,
  `emit_haptic`, `enable_physics`, `set_physics_limits`, `add_rigid_body`, `apply_impulse`,
  `apply_force`, `set_linear_velocity`, `set_angular_velocity`, `teleport_body`, `set_gravity`,
  `set_fixed_timestep`, `set_interpolation_enabled`, `set_fixed_step_callback`,
  `physics_stats`, `load_wasm_system_bytes`, `load_wasm_system_file`,
  `unload_wasm_system`, `load_wasm_schedule`, `merge_wasm_runtime`,
  `merge_animation_system`, `set_skeleton_bone_order`, `make_ui_system`,
  `install_ui_system`, `ui_input_state`, `get_ui_focused_element_id`,
  `wasm_schedule`, `wasm_stage_metadata`, `wasm_stats`, `start_sim_worker`,
  `stop_sim_worker`, and race-free `stats()` snapshot copy.

---

## ECS (`src/ecs/`)

### `components.h`

* `render_flags` (aliases `SkollaRenderFlags`), `RootTag` (O(1) empty tag),
  `LocalTransform`, `WorldTransform`, `PrevWorldTransform`,
  `PrevLocalTransform`, `RenderPose`, `HierarchyNode`,
  `Renderable`, `RenderHandle`, `BodyMotionType`, `ColliderShapeType`,
  `Collider`, `RigidBody`, `PhysicsBodyHandle`, `DemoWave`, `DemoOrbit`,
  and `ScriptData` (64-byte POD synced with WASM linear memory).
* Physics tags that limit per-tick passes to what can have changed:
  `CompoundPart`, `CompoundRebuildTag`, `CompoundMovedTag`,
  `StaticBodyTag`, `KinematicBodyTag`, `CarriedBodyTag`, `SpawnPendingTag`,
  `TeleportPendingTag`, `MovedBodyTag`.

### `hierarchy.h` / `hierarchy.cpp`

* `attach_child(registry, parent, child)` — validates entities, rejects cycles
  via ancestor walk, unlinks old parent cleanly without stale `RootTag`, drops
  `RootTag` in O(1), and prepends `child` to `parent`'s sibling list.
* `unlink_from_parent(registry, child)` — splices `child` out of parent and
  sibling links (used before re-parenting and `destroy_entity`).
* `detach_child(registry, child)` — unlinks and restores `RootTag`.
* `has_children(registry, entity)` / `collect_subtree(registry, entity, out)` —
  child test and iterative subtree gather.
* `update_world_transforms(registry, scratch)` — iterates `RootTag` view;
  childless roots finish in a direct copy fast path, while trees propagate via
  iterative DFS with zero per-frame allocation.
* Spawned Dynamic bodies keep their Jolt-owned `WorldTransform` during
  propagation; their `LocalTransform` is derived from it.
* `resolve_world_transform(registry, entity, scratch)` — current world
  transform of one entity from its ancestor chain, for use between steps
  (`teleport_body`, early spawn in `apply_impulse` / `apply_force`).
* `update_moved_body_subtrees(registry, scratch)` — after a physics step,
  propagates only below the Dynamic bodies tagged `MovedBodyTag`.
* `snapshot_previous_transforms(registry, scratch)` — per fixed tick: captures
  `WorldTransform -> PrevWorldTransform` for bodies that moved and
  `LocalTransform -> PrevLocalTransform` for non-Dynamic descendants of bodies.
* `commit_fixed_step_locals` / `snap_externally_changed_locals` — separate
  in-tick writes (interpolated) from between-tick writes (shown immediately).
* `build_render_poses(registry, alpha, scratch)` — rebuilds `RenderPose`:
  moved bodies interpolate `Prev -> World`; descendants (including carried
  Kinematic bodies) compose from the parent's pose.
* `sync_subtree_teleport(registry, root, scratch)` — snaps `WorldTransform` and
  `PrevWorldTransform` across a subtree on teleport.

---

## Physics (`src/physics/`)

### `physics_world.h` / `physics_world.cpp` — Encapsulated Jolt Physics Backend

* pImpl-isolated `PhysicsWorld` (zero Jolt headers exposed to engine/ECS/tests)
  with process-wide ref-counted `JoltGlobalGuard`, `NonMoving`/`Moving` object
  and broadphase layers, `SkollaTempAllocator` (pre-allocated stack arena sized
  from `max_contact_constraints`, with graceful fallback counter),
  `JobSystemThreadPool` / single-threaded job system, a shared shape cache,
  `SkollaSleepListener`, `SkollaCarrierGroupFilter`, and an opt-in
  `SkollaContactListener` (`collect_contact_stats`).
* `sync_spawns` (batched body creation, or a single entity; sets `LinearCast`
  for `continuous_collision`), `refresh_composition`, `update_compounds`,
  `apply_pose_changes` (teleports + moved Static bodies),
  `track_kinematic_motion`, `sync_from_ecs` (`MoveKinematic` + broadphase
  optimize), `step` (rate-limited capacity warning), `sync_to_ecs` (awake and
  just-slept bodies only), `destroy_body` (destroy, teleport, and gravity
  changes wake sleepers), `apply_impulse`, `apply_force`,
  `set_linear_velocity`, `set_angular_velocity`, `set_body_transform`,
  `set_gravity`, and `stats`.
* A solid Static collider below a Dynamic body becomes a `CompoundPart`: a sub
  shape of that body's `MutableCompoundShape`, rebuilt when parts come or go and
  modified in place when they move relative to the body.
* A Kinematic body or sensor below a Dynamic one is *carried*: it never
  collides with that ancestor, collides with everything else, and adds no mass
  or shape to the ancestor.
* Frame driven Kinematic bodies move `fixed_dt / accumulator` of the way from
  their Jolt pose to `WorldTransform` each tick, giving the true velocity at any
  host frame rate.

---

## WASM Runtime (`src/wasm/`)

### `wasm_abi.h` — Guest/Host Linear-Memory POD ABI

* Pure ISO C11/C++20 structs with compile-time size pins (`SKOLLA_WASM_ABI_VERSION = 1u`):
  `SkollaWasmComponentBit`, `SkollaWasmSystemFlags`, `SkollaWasmTransform` (40 B),
  `SkollaWasmRenderable` (8 B), `SkollaWasmPhysicsBody` (32 B),
  `SkollaWasmScriptData` (64 B), `SkollaWasmSystemDesc` (96 B),
  `SkollaWasmFrameContext` (80 B), `SkollaWasmCommandType`, and `SkollaWasmCommand`
  (64 B).

### `dependency_graph.h` / `dependency_graph.cpp` — Component-Dependency Graph

* `systems_conflict(a, b)` — checks R/W and W/W component hazards, command
  serialization, and disjoint `ScriptData::kind` entity subsets.
* `build_runtime_schedule(systems, out_schedule)` — verifies explicit
  `run_after`/`run_before` edges for cycles, resolves component hazards
  deterministically by `(priority, index)` using incremental transitive closure
  (never introduces false cycles), and produces conflict-free `ScheduleWave`s.
* `load_baked_schedule(path, systems, out_schedule)` — parses and validates a
  precalculated `skolla_systems.graph` table (version, system bijection, mask
  parity, conflict-free waves, explicit ordering); `load_or_build_schedule()`
  falls back cleanly to `build_runtime_schedule()` when absent or stale.
  `wave` lines describe the variable stage, `fixed_wave` lines the fixed one
  (`graph_has_fixed_waves()`); each stage is validated on its own.
* `serialize_schedule(schedule, systems)` / `serialize_schedules(...)` (both
  stages) — emit canonical `skolla_systems.graph` text for offline baking.

### `wasm_runtime.h` / `wasm_runtime.cpp` — Encapsulated WAMR Host

* pImpl-isolated `WasmRuntime` wrapping WAMR (`WAMR-2.4.6`) with process-global
  ref-counted init/destroy, strict export signature validation, static and
  dynamic/guest-alloc transfer arenas, bulk EnTT -> linear-memory gather,
  single-call `wasm_system_update(dt, entity_count)`, post-call base-pointer
  refresh (safe across guest `memory.grow`), `write_mask`-only scatter with
  finiteness checks, trap containment, and bulk deferred `SkollaWasmCommand`
  execution. Component storages are resolved once per stage and each scan is
  driven by the smallest one; bit-identical records are not scattered.
  Repeating faults are logged on the first and every 600th occurrence. In
  Compiled Mode an unusable `.aot` falls back to its `.wasm` sibling.
* `adopt(staged, graph)` — adds another runtime's systems (additive scene
  loading), keeping running instances; all or nothing.
* Guest calls run under `WasmSystemConfig::instruction_budget` (scene token
  `instruction_budget`): WAMR instruction metering when interpreted, the
  `skolla.fuel` global for AOT. An exhausted system is disabled
  (`WasmRuntimeStats::budget_exhausted`). For bytecode, the start function,
  `__post_instantiate` and `__wasm_call_ctors` are taken over from WAMR
  (`defer_load_hooks`) so that they run under the budget too.

### `tools/skolla_aotc.py` — AOT Compiler Wrapper

* Adds bounds-check flags, injects fuel checks at every function entry and loop
  header, adds an unused `memory.size` (otherwise wamrc freezes the memory size
  and the host cannot grow its transfer arena), and stamps the `skolla.aot`
  section the runtime requires.

---

## Animation (`src/animation/`)

### `animation_system.h` / `animation_system.cpp` — ozz-animation Backend

* Skeleton and clip loading with truncation-safe archive reads, joint-order
  mapping, `set_bone_order` and `set_inverse_bind_matrices`.
* `reserve_ids_from` / `absorb` — additive, transactional scene loading.
* `ozz_validate.h` / `.cpp` — `validate_animation_data` checks the invariants
  ozz's sampler relies on (the one file using ozz's private key layouts).
* `advance` then `begin_rigs` / `queue_rig` / `set_rig_offset` /
  `evaluate_rigs` — two-phase evaluation so bones are laid out per batch.

---

## UI (`src/ui/`)

### `ui_system.h` / `ui_system.cpp` — Headless RmlUi Backend

* `RenderInterface` writing into the frame buffer (CPU transforms and clip
  masks, texture announcements on first draw) and embedded 8x8 font engine.
* `process_inputs` — routes events (including gamepad navigation) and sets
  `ui_flags`; `release_all_inputs`, `input_state`, `focused_element_id`.
* `open_document_file` / `show_document` / `close_document` — lets the scene
  loader validate documents before committing.
* Holds one process-wide lock around RmlUi; its log messages are emitted after
  unlocking.

---

## Unity Bindings (`bindings/unity/`)

* `SkollaNative.cs` — C-ABI mirror. `SkollaHost.cs` — engine lifetime, `Frame()`,
  command handling and UI state.
* `SkollaInputForwarder.cs` — Input System to `SkollaInputEvent`.
* `SkollaInstancedRenderer.cs` — batched instance drawing.
* `SkollaUIRenderer.cs` + `Resources/SkollaUI.shader` — UI overlay drawing.
* `SkollaUnityDemo.cs`, `skolla_scene.txt`, `hud.rml` — the demo.

---

## API Shim (`src/api/skolla_engine_c_api.cpp`)

* Implements the 6 exported `SKOLLA_API` `noexcept` C-ABI functions, validating
  null handles, `abi_version`, `struct_size`, and `event_stride`, and catching
  all C++ exceptions into `SkollaResult` codes.
