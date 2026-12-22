# Meta-Game Engine: Architecture Reference

High-level diagrams and the memory-alignment reference for the C-ABI boundary.
The authoritative implementation contract is
`meta-game-engine-implementation-plan.md`; this file mirrors what is built so
far and where later phases attach.

## One-Way Data Flow

```
+------------------+        +---------------------------------+        +-------------------+
| Host Game Engine | input  |        Meta-Engine (headless)    | output | Host Game Engine  |
| (Unity/Godot/    |------->|  EnTT ECS  hierarchy  physics    |------->| (render only)     |
|  Unreal)         | raw    |  WASM sys  UI (RmlUi)  anim(ozz) | flat   |  GPU rasterizer   |
|  input forwarder | events |  snapshot builder  cmd queue     | POD    |  asset streamer   |
+------------------+        +---------------------------------+        +-------------------+
        ^                                                                    |
        |              NEVER: engine queries scene state from host           |
        +------------------------------------------------------------------+
```

## Frame Pipeline (per `meta_engine_step`)

```
meta_engine_push_input()  -->  [lock-free SPSC ring]  ----+
                                                          v
meta_engine_step(dt):   drain input -> hierarchy DFS (local->world)
                       -> flatten renderables -> write WriteBuffer
                                                          |
                                                          v
meta_engine_swap_and_poll():  atomic index flip  ->  host reads ReadBuffer
```

Double buffering (plan rule 4.2): while the host rasterizes frame N from
`ReadBuffer`, the next `step()` writes frame N+1 into `WriteBuffer`. The flip
is a single atomic store/load pair - no mutex anywhere on the frame path.
Host contract: a snapshot is valid until the *next* `swap_and_poll` call.

## C-ABI Memory Layout Reference

All structs are POD, fixed-width types only, pinned by `static_assert`s in
`include/meta_engine/meta_engine_c_api.h` (compile-time ABI regression
guards, plan rule 6.3).

| Struct                  | Size | Alignment | Hot/Cold | Producer                          |
|-------------------------|------|-----------|----------|-----------------------------------|
| `MetaRenderTransform`   | 48 B | 16 B      | hot      | hierarchy flatten pass            |
| `MetaBoneMatrix`        | 64 B | 16 B      | hot      | ozz evaluator (Phase 4)           |
| `MetaUIVertex`          | 20 B | 4 B       | hot      | RmlUi backend (Phase 4)          |
| `MetaUIDrawCommand`    | 28 B | 4 B       | hot      | RmlUi backend (Phase 4)          |
| `MetaCommand`           | 16 B | 4 B       | cold     | lifecycle/asset streaming queue  |
| `MetaFrameSnapshot`    | 112 B | 8 B      | per-frame | SnapshotManager::publish()       |
| `MetaInputEvent`        | 32 B | 4 B       | input    | host -> lock-free SPSC ring      |

## Threading Model (Phase 1)

| Call                       | Thread                          | Blocking |
|----------------------------|---------------------------------|----------|
| `meta_engine_create/destroy`| main thread                     | no       |
| `meta_engine_push_input`    | any single producer thread      | never (drop + count on overflow) |
| `meta_engine_step`          | simulation thread               | no       |
| `meta_engine_swap_and_poll` | host frame boundary (render)    | no (lock-free flip) |

The simulation currently runs on the thread that calls `step()`; the
double-buffer design already isolates read/write sides so a dedicated worker
thread drops in without touching the C-ABI.

## Zero-Mistake Zones (enforced)

1. **No per-entity FFI** - the boundary exposes exactly five functions; all
   per-frame data crosses in the single `meta_swap_and_poll` batch.
2. **No locks on the frame path** - SPSC ring + atomic index flip only.
3. **WASM batch rule (Phase 3)** - component slices memcpy'd into linear
   memory, one `wasm_system_update(dt, count)` call, one bulk read-back.
4. **Zero asset stalls** - the engine only emits `META_CMD_REGISTER_ASSET`
   and keeps simulating; the host loads asynchronously.

## Phase Status

| Phase | Scope                                    | Status  |
|-------|------------------------------------------|---------|
| 1     | C-ABI bridge, double-buffered snapshots, hierarchy flattening, scene loader + placeholder systems | done |
| 2     | Jolt Physics, fixed-timestep accumulator  | planned |
| 3     | WASM runtime, archetype graph, batch sync | planned |
| 4     | RmlUi UI + ozz-animation                 | planned |
| 5     | Unity reference binding (unsafe P/Invoke, Burst TRS->mat4 pack job, RenderMeshInstanced batching, REGISTER_ASSET flow) | reference done |
