# Meta-Game Engine — Top-to-Bottom Function Reference

A function-by-function walkthrough of every file under `include/` and `src/`,
written top-to-bottom in file order. For the big picture see
`docs/architecture.md`.

---

## Public headers (`include/meta_engine/`)

### `meta_engine_c_api.h` — the C-ABI boundary

The only contract between the engine and a host game engine (Unity, Godot,
Unreal). Strict C11, POD-only, fixed-width types, no per-entity FFI calls.

#### Portability macro shims

- **`META_ALIGNAS(n)`** — Routes `alignas` through the syntax each compiler
  accepts: C++ keyword, `__declspec(align)` on MSVC C, GCC/Clang
  `__attribute__((aligned))` in C mode (the standard `_Alignas` specifier
  cannot legally sit between `struct` and the tag).
- **`META_STATIC_ASSERT(cond, msg)`** — `static_assert` in C++,
  `_Static_assert` in C11, and a negative-array typedef trick for pre-C11.
- **`META_ALIGNOF(t)`** — `alignof` / `_Alignof` equivalent of the above.
- **`META_NOEXCEPT`** — `noexcept` in C++, empty in C (no keyword there).

#### Structs (all POD, sizes pinned by static asserts)

- **`MetaRenderTransform`** (48 bytes, 16-byte aligned) — Hot path: one dense
  world-space transform per renderable entity. Position (3 floats), rotation
  (unit quaternion, Hamilton order), scale (3 floats), `asset_id` (index into
  the host's asset cache), and `flags` bitmask (bit0 visible, bit1 dirty,
  bit2 cast shadows). Laid out so the host can feed it straight into GPU
  instancing with zero marshalling.
- **`MetaBoneMatrix`** (64 bytes) — Animation path (Phase 4): one flat
  column-major 4×4 bone matrix as `float[16]`, memcpy-able into host constant
  buffers.
- **`MetaUIVertex`** (20 bytes) — UI path (Phase 4): screen-space position,
  packed 32-bit RGBA color, UV coordinates. Direct vertex-buffer upload.
- **`MetaUIDrawCommand`** (28 bytes) — UI path: one draw batch = index range
  (`index_offset`, `index_count`), `texture_id`, and a scissor rect
  (`scissor_w/h == -1` disables clipping).
- **`MetaCommand`** (16 bytes) — Cold path: one lifecycle/asset-streaming
  command. `type` (a `MetaCommandType`), `handle_id` (render handle or asset
  id), `secondary_id` (asset id for INSTANTIATE), and `path_offset` (byte
  offset into the snapshot's string arena; strings are never inlined into
  commands).
- **`MetaCommandType` (enum)** — `META_CMD_REGISTER_ASSET` (host starts an
  async load), `META_CMD_UNREGISTER_ASSET`, `META_CMD_INSTANTIATE` (create a
  render instance), `META_CMD_DESTROY` (destroy a render instance). All
  one-way requests; the engine never blocks on the host.
- **`MetaFrameSnapshot`** (112 bytes) — The single per-frame object returned
  by `meta_engine_swap_and_poll()`. Holds pointers + counts for the transform
  array, bone matrices, UI vertex/index/draw-command buffers, the lifecycle
  command queue, and the string arena backing command paths. Every buffer is
  engine-owned and valid until the *next* poll (frame-boundary contract).
- **Static assertions** — Compile-time guards pinning every struct size and
  the 16-byte alignments, so any ABI regression fails the build instead of
  corrupting host bindings.

#### Entry-point functions (the five exported symbols)

- **`meta_engine_create(project_root_path, is_compiled_mode)`** —
  Heap-constructs an engine and returns an opaque handle (NULL on allocation
  failure). `project_root_path` may be NULL (API-driven mode, logged
  warning); `is_compiled_mode` selects Compiled vs Interpreted mode. Main
  thread only, never throws.
- **`meta_engine_destroy(engine)`** — Deletes the engine and frees all
  snapshot memory; previously returned snapshot pointers become invalid.
  NULL handle is a documented no-op.
- **`meta_engine_push_input(engine, input_events, count)`** — Copies a
  contiguous batch of `MetaInputEvent` (declared in `meta_input_event.h`,
  passed here as `const void*` so the event format can evolve without
  breaking these five symbols) into a lock-free staging queue. Safe on any
  single producer thread, concurrent with `step`. Never blocks; overflow
  events are dropped and counted.
- **`meta_engine_step(engine, delta_time)`** — Advances the simulation one
  frame: drain input → run gameplay systems → propagate hierarchy → rebuild
  the write-side frame buffer. The rebuilt frame is *not* visible to the host
  until the next swap-and-poll.
- **`meta_engine_swap_and_poll(engine, out_snapshot)`** — THE per-frame sync
  point: atomically flips the engine's two frame buffers and copies the
  freshly published snapshot POD into `*out_snapshot`. No mutexes; the
  previous snapshot's pointers become write-target memory on the next step,
  so the host must finish rendering before polling again.

---

### `meta_input_event.h` — raw input format

Defines the layout behind `meta_engine_push_input`'s `const void*` buffer.
Same ABI discipline: POD, fixed-width, statically asserted size.

- **`MetaInputDeviceType` (enum)** — `META_INPUT_KEYBOARD`, `META_INPUT_MOUSE`
  (motion in `analog_x/y`), `META_INPUT_GAMEPAD`.
- **`MetaInputAction` (enum)** — `RELEASE` (0), `PRESS` (1), `REPEAT` (2, OS
  key repeat), `MOVE` (3, pure motion).
- **`MetaInputModifier` (enum)** — Bitmask: `SHIFT`, `CTRL`, `ALT`, `META`,
  `NUMLOCK`.
- **`MetaInputEvent`** (32 bytes, asserted) — One raw event: `device_type`,
  `code` (key/button/axis index in a host-defined namespace), `analog_x/y`
  (mouse position/delta or gamepad axis in [-1,1]), `action`, `modifiers`,
  and two reserved padding fields. Unused fields are zero.

---

## Internal core (`src/core/`)

### `math.h` — dependency-free TRS math

Inline-only scalar math serving the hierarchy propagation hot path. Kept
separate from physics (Jolt in Phase 2 brings its own types).

- **`struct Vec3`** — 3 floats with `constexpr` +, -, and scalar `*`.
- **`cw_mul(a, b)`** — Component-wise vector product; used for scale
  composition through the hierarchy.
- **`struct Quat`** — Unit quaternion as (x, y, z, w), deliberately matching
  the `MetaRenderTransform` field layout so flattening is a plain copy.
  Default-constructs to identity.
- **`quat_identity()`** — Returns the no-rotation quaternion.
- **`quat_from_axis_angle(axis, radians)`** — Builds a quaternion from a
  *normalized* axis and angle: axis·sin(θ/2), w = cos(θ/2).
- **`quat_mul(a, b)`** — Hamilton product (rotation `a` applied after `b`);
  the standard 4-term expansion.
- **`quat_normalize(q)`** — Divides by the 4D length; a degenerate
  (near-zero-length) input falls back to identity so propagation never
  produces NaNs.
- **`quat_rotate(q, v)`** — Rotates a vector by a unit quaternion using the
  branch-free form `v + 2w·t + 2·cross(q.xyz, t)` with `t = cross(q.xyz, v)`
  — cheaper than building a rotation matrix for the once-per-child rotate
  done in propagation.
- **`struct TRS`** — Decomposed transform (position, rotation, scale with
  scale defaulting to 1). Kept decomposed (not a mat4) because TRS
  composition is exact and the C-ABI wants pos/quat/scale triplets directly.
- **`compose(parent, local)`** — The heart of hierarchy propagation:
  `world = parent * local`. Scale composes component-wise (shear from
  non-uniform rotated parent scale is not representable and intentionally
  dropped), rotation is a Hamilton product re-normalized to fight drift,
  position is `parent.p + parent.r·(parent.s·local.p)`.

### `log.h` — internal logging macros

- **`META_LOG(tag, fmt, ...)`** — Writes `[meta-engine][tag] file:line: msg`
  to stderr. Uses `##__VA_ARGS__` so zero-argument calls compile.
- **`META_LOG_ERROR(fmt, ...)` / `META_LOG_WARN(fmt, ...)`** — Tagged
  convenience wrappers. Enforces plan rule 6.4: no silent failures.

### `input_queue.h` — lock-free SPSC ring buffer

Stages input events between the host's producer thread and the simulation's
consumer thread without any mutex (plan rule 4.2). Classic free-running
head/tail ring with acquire/release ordering; both counters are 32-bit and
wrapping is harmless because all comparisons use subtraction.

- **`try_push(event)`** (producer) — Reads `tail_` (relaxed), checks fullness
  against a *cached* `head_`; if it looks full, refreshes the cache from
  `head_` with acquire and re-checks (double-check pattern avoids an atomic
  read on every push). On success: writes the slot (`slots_[tail & mask]`),
  stores `tail_ + 1` with **release** (payload becomes visible before the
  new tail). On failure: increments `dropped_` and returns false — drops are
  counted, never silent or blocking.
- **`try_pop(out)`** (consumer) — Mirror image: reads `head_` (relaxed),
  checks emptiness against a cached `tail_`, refreshes with acquire and
  re-checks. Copies the slot out, stores `head_ + 1` with release, returns
  true. Returns false when empty.
- **`dropped()`** — Relaxed load of the monotonically increasing drop
  counter (surfaced through `MetaEngine::stats()`).
- **Internals** — `kCapacity = 256` (power of two → mask instead of modulo);
  `head_cache_`/`tail_cache_` are per-thread views of the other side's
  counter, cutting cache-line ping-pong to roughly once per ring fill.

### `snapshot_manager.h` / `snapshot_manager.cpp` — double-buffered snapshots

Two complete frame buffers (A/B); the host reads the published one while the
simulation writes the other. Publishing is a single atomic index flip — the
zero-mutex hot path.

- **`FrameBuffer::clear()`** — `clear()`s every vector (transforms, bone
  matrices, UI vertices/indices/draw commands, commands, string arena)
  *without* shrinking: after the first frames all pushes reuse warmed
  capacity, so the steady state has zero heap traffic.
- **`begin_write()`** (simulation thread) — Returns
  `buffers_[1 - published_]`: by definition the buffer the host is *not*
  reading, so filling it cannot tear a frame under rasterization.
- **`publish()`** (frame boundary) — Assembles the C-ABI view: fills the
  buffer's `MetaFrameSnapshot` with `data()` pointers + size casts (empty
  vectors yield NULL, which is legal — hosts must honor counts). Then
  performs the single atomic flip: `published_` stores `1 - published_` with
  **release**, pairing with the acquire load in `published_snapshot()` so
  every payload write is visible to the host before the flip is.
- **`published_snapshot()`** (host thread) — Acquire-loads the published
  index and returns that buffer's snapshot POD. Valid until the next
  `publish()`.

### `demo_systems.h` / `demo_systems.cpp` — Phase 1 placeholder gameplay

Stand-ins for the Phase 3 WASM system runtime; they demonstrate the bulk
component access pattern the WASM batch copy will use (one pass over a
tagged set, no per-entity callbacks).

- **`keys` namespace** — Host-defined key codes shared with the Unity
  binding: W/S raise/lower wave amplitude, A/D slow/speed wave travel, with
  arrow-key aliases (`kKeyUp` etc.).
- **`struct DemoState`** — Mutable wave parameters: `amplitude` (1.2),
  `travel_speed` (2.4), and accumulated `time`.
- **`update_wave_system(registry, state, dt, input_events)`** —
  1. Advances `state.time += dt`.
  2. Consumes the drained input batch: only `PRESS`/`REPEAT` actions matter;
     W/↑ and S/↓ add/subtract `0.8·dt` amplitude, A/← and D/→
     subtract/add `1.0·dt` travel speed; both clamp at 0 (never inverted).
  3. Bulk-updates every `DemoWave` entity's local Y as a travelling sine
     field: `y = base_y + A·sin(k·x + 0.35·z − phase)` with fixed wave
     number `k = 0.55` and `phase = time·travel_speed`.
- **`update_orbit_system(registry, dt)`** — For every `DemoOrbit` entity:
  advances `angle += speed·dt` and rewrites the *local* x/z onto the orbit
  circle (`radius·cos(angle)`, `radius·sin(angle)`). The hierarchy
  propagation then composes the final world transform, so planet→moon
  chains nest naturally.

### `scene_loader.h` / `scene_loader.cpp` — Interpreted-Mode scene file loader

Parses a plain-text scene (`<project_root>/meta_scene.txt`) — the
"content files instead of engine recompiles" population path. Grammar:
whitespace-separated tokens, `#` comments; directives `asset`, `wave_grid`,
`entity`. Malformed input aborts the load with a logged line number (never
silent, no partial-scene masquerading).

- **`tokenize(line)`** (internal) — Splits on whitespace via `istringstream`,
  stopping at a token starting with `#` (comment runs to end of line).
- **`parse_float(tok, out, path, line_no)`** (internal) — `std::stof` with a
  catch; logs `'<tok>' is not a number` with file:line on failure and
  returns false.
- **`parse_u32(tok, out, path, line_no)`** (internal) — Same pattern with
  `std::stoul` for unsigned integers.
- **`load_scene_file(engine, path)`** — The main directive loop:
  - *Missing file* is not an error: logged as "API-driven mode assumed",
    returns 0.
  - **`asset <id> <name…>`** — Re-joins remaining tokens as the name (URIs
    may contain spaces) and calls `engine.register_asset(id, name)`, which
    later flows out as `META_CMD_REGISTER_ASSET` through the string arena.
  - **`wave_grid <nx> <ny> <spacing> <id>`** — Validates geometry
    (`nx, ny > 0`, `spacing > 0`), centers the sheet at the origin
    (`ox/oz = -(n-1)/2·spacing`), then spawns `nx·ny` entities via
    `engine.create_entity` and tags each with `DemoWave{base_position}`.
  - **`entity <name> [parent <p>] [pos x y z] [scale s] [asset <id>] [orbit <speed>]`**
    — Parses optional keyword/value pairs in any order: `parent` resolves a
    previously-named entity (unknown name → error, abort); `pos`/`scale` set
    the local TRS; `asset` is mandatory (missing → error); `orbit` derives
    the radius from the local x/z magnitude and tags the entity
    `DemoOrbit{radius, speed, 0}`. Duplicate names are rejected. Creates the
    entity, attaches it under its parent if any, and records its name for
    later `parent` references.
  - Anything else: "unrecognized directive" error, abort. Returns the
    entity count either way.

### `engine.h` / `engine.cpp` — MetaEngine, the simulation core

The class behind the opaque C-ABI handle. Owns the ECS registry, both
snapshot buffers, the input queue, and every published pointer. Thread
model: `push_input` on any single producer thread, `step` on the simulation
thread, `swap_and_poll` at the host's frame boundary.

#### Data members (context for the functions)

- `registry_` — the EnTT world; `roots_` — explicit hierarchy-root list (avoids
  scanning all entities for parentless nodes each frame);
  `traversal_scratch_` / `destroy_scratch_` / `drained_events_` — reusable
  buffers (no per-frame allocation); `pending_commands_` — lifecycle commands
  accumulated between steps; `pending_asset_strings_` — REGISTER_ASSET
  commands paired with their string payloads (offsets patched at snapshot
  build time); `demo_state_` — placeholder gameplay state; `snapshots_` /
  `input_queue_` — the double buffer and SPSC queue; `next_render_handle_` —
  host-facing handle allocator (0 reserved = "not host-instantiated yet").

#### Functions

- **`MetaEngine(project_root, compiled_mode)`** — Stores the root and mode;
  logs a warning if the root is empty, otherwise calls
  `try_load_project_scene_()` to populate from content.
- **`try_load_project_scene_()`** — Builds `<root>/meta_scene.txt` and hands
  it to `scene::load_scene_file`, logging how many entities were loaded.
  API-driven projects simply have no file.
- **`register_asset(asset_id, name)`** — Builds a `META_CMD_REGISTER_ASSET`
  command with a *provisional* `path_offset = 0` and stashes it with its
  string in `pending_asset_strings_`; the real offset can only be known when
  the per-frame string arena is assembled. Bumps `commands_emitted`.
- **`create_entity(local_trs, asset_id, flags)`** — Creates an EnTT entity
  with `LocalTransform`, `WorldTransform` (seeded with local so it is valid
  even before the first step), and `Renderable` components, then appends it
  to `roots_` (new entities are roots until attached). Counts it in stats.
- **`attach(parent, child)`** — Delegates to `hierarchy::attach_child`.
- **`destroy_entity(entity)`** — Subtree teardown in the right order:
  1. Validates the entity (logged warning + return if invalid).
  2. `hierarchy::collect_subtree` gathers the whole subtree *before*
     components vanish.
  3. For each subtree entity carrying a non-zero `RenderHandle`, queues a
     `META_CMD_DESTROY` with that handle (handle 0 = never sent to host =
     nothing to destroy host-side).
  4. Removes the subtree root from `roots_`, destroys all entities, then
     prunes any now-stale root entries (safety net for
     detach-before-destroy orderings).
- **`set_local_transform(entity, trs)`** — Validates + logs, then overwrites
  the entity's `LocalTransform.trs` (authoring/animation path).
- **`push_input(events, count)`** — Rejects a null array with non-zero count
  (logged). Bulk-stages each event via `input_queue_.try_push` — one branch
  per event, zero processing on the caller's thread. Updates
  `inputs_received` and `inputs_dropped` (drops are always counted) and
  returns how many were staged.
- **`step(delta_time)`** — The frame pipeline, in order:
  1. Drain the input queue in one pass into `drained_events_` (counting
     `inputs_processed`).
  2. Run the placeholder systems in bulk: `update_wave_system` (input +
     field), `update_orbit_system`.
  3. `hierarchy::update_world_transforms` — local → world propagation.
  4. `snapshots_.begin_write()` + `flatten_renderables_` — one contiguous
     pass into the buffer the host is not reading.
  5. Append `pending_commands_` (destroy etc.) after the transform batch,
     clear it, and `flush_pending_asset_strings_`.
  Publishing is deliberately *not* here — the host controls the flip.
- **`flatten_renderables_(buffer)`** (private) — Iterates
  `view<const WorldTransform, const Renderable>`; on first sight of a
  renderable it allocates a stable `RenderHandle` and emits one
  `META_CMD_INSTANTIATE` (handle + asset id) — after that the host only ever
  sees the transform stream. Copies each world TRS field-by-field into a
  `MetaRenderTransform` (member order matches the ABI struct, so it is a
  straight copy with no swizzling) plus `asset_id`/`flags`.
- **`flush_pending_asset_strings_(buffer)`** (private) — For each pending
  REGISTER_ASSET pair: records `cmd.path_offset = string_arena.size()`,
  appends the name + NUL terminator to the arena, and pushes the patched
  command. The host is contractually required to drain the command queue
  every frame, so both land in the same snapshot. Clears the pending list.
- **`swap_and_poll(out)`** (public) — Null `out` is a logged no-op (no flip).
  Otherwise: `snapshots_.publish()` (the single atomic flip), bumps
  `frames_published`, and copies the published snapshot POD into `*out`.
- **`registry()`** — Authoring/loader access to the raw ECS world; the seam
  the scene loader uses. Deliberately not in the C-ABI (no per-entity FFI).
- **`demo_state()`, `stats()`, `is_compiled_mode()`, `project_root()`** —
  Read-only accessors for tests/debug UIs (stats are advisory from any
  thread).

---

## ECS (`src/ecs/`)

### `components.h` — component definitions

Plain aggregates (EnTT sparse-set friendly; memcpy-able slices for future
archetype/WASM phases).

- **`render_flags` namespace** — Bitmask for `Renderable.flags` /
  `MetaRenderTransform.flags`: `kVisible` (bit0), `kDirty` (bit1),
  `kCastShadows` (bit2). Kept internal until the flag set is frozen.
- **`LocalTransform`** — Parent-space TRS; presence = participates in
  propagation.
- **`WorldTransform`** — Root-space TRS, recomputed every step; written by
  `update_world_transforms`, read by the flatten pass.
- **`HierarchyNode`** — Tree linkage: `parent`, `first_child`,
  `prev_sibling`, `next_sibling`. A linked-list children encoding (instead
  of parent→vector) keeps relinking O(1), is stable across reallocation, and
  lets the whole tree be walked in one iterative DFS with no allocation.
- **`Renderable`** — Marks an entity renderable; `asset_id` + `flags` are
  carried verbatim into the snapshot's `MetaRenderTransform`.
- **`RenderHandle`** — Stable host-facing instance id assigned on first
  flatten; 0 is reserved and marks "not yet known to the host". Stays stable
  across frames even though EnTT recycles entity ids.
- **`DemoWave`** — Tags a wave-grid cube; stores its `base_position` so the
  sine field is a pure function of position + time.
- **`DemoOrbit`** — Tags an orbiting body: `radius`, `speed`, current
  `angle`.

### `hierarchy.h` / `hierarchy.cpp` — tree bookkeeping + propagation

- **`attach_child(registry, roots, parent, child)`** — Re-parents `child`
  under `parent` as its new *first child*. Rejects invalid/self attachment
  (logged). If the child already has a parent it is detached first (keeping
  the old sibling chain consistent); if it was a root it is removed from
  `roots`. Then: child's `next_sibling` = parent's old first child, the old
  first child's `prev_sibling` = child, and parent's `first_child` = child —
  an O(1) insert touching exactly one existing link.
- **`detach_child(registry, roots, child)`** — No-ops when the child is
  invalid, node-less, or already parentless. Otherwise splices it out of the
  sibling list (parent's `first_child` pointer if it was the head, plus
  prev/next neighbor relinks — each guarded by a `registry.valid` check),
  clears its linkage, and pushes it onto `roots` as a new root.
- **`collect_subtree(registry, entity, out_entities)`** — Gathers the entity
  and all descendants in depth-first order, *without recursion*: the output
  vector doubles as the traversal queue (grow-and-index). Children are
  appended by walking `first_child` → `next_sibling` chains. Used by
  `destroy_entity` so DESTROY commands are emitted before components vanish.
- **`update_world_transforms(registry, roots, traversal_scratch)`** — The
  per-frame local→world pass:
  - Clears the reusable stack; skips stale root entries (safety net).
  - Roots do **not** need a `HierarchyNode` (a childless root never had
    children attached); they do need both transforms — missing ones are a
    logged scene-authoring error and skip the subtree.
  - Root: `world = local` verbatim; push onto the stack.
  - Iterative DFS: pop a node whose world TRS is final, walk its children,
    compose each child's world via `math::compose(parent_world, child_local)`
    and push it. Children are visited in reverse insertion order (stack
    LIFO) — harmless, since sibling order has no semantic effect on
    propagation. Unbounded tree depth never risks stack overflow, and there
    is no per-frame allocation.

---

## API shim (`src/api/`)

### `meta_engine_c_api.cpp` — C-ABI implementation

Thin noexcept wrappers converting C++ exceptions into logged errors / null
returns — nothing ever throws across the boundary.

- **`meta_engine_create`** — Builds `std::string root` (NULL → empty,
  documented API-driven mode), `new MetaEngine(...)` inside a try block.
  `bad_alloc` → "out of memory" + NULL; `std::exception` → its `what()`
  logged + NULL; anything else → "unknown failure" + NULL.
- **`meta_engine_destroy`** — NULL is a documented no-op. Otherwise
  `delete static_cast<MetaEngine*>(engine)` wrapped in a catch-all (the
  guard is unconditional even though destructors are noexcept-by-design).
- **`meta_engine_push_input`** — Logs + ignores a null engine handle or a
  null buffer with non-zero count. Casts `void*` → `const MetaInputEvent*`
  (the void-ptr keeps the five entry-point symbols stable while the event
  format evolves) and forwards to `MetaEngine::push_input`, catch-all
  logged.
- **`meta_engine_step`** — Null handle logged + ignored; forwards
  `delta_time` to `MetaEngine::step` inside try/catch (exception `what()`
  or "unknown failure").
- **`meta_engine_swap_and_poll`** — Same pattern: null handle logged +
  ignored; forwards `out_snapshot` to `MetaEngine::swap_and_poll` with
  try/catch conversion.
