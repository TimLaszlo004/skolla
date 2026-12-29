# WASM Gameplay Runtime (WAMR) & Scheduler

Skolla embeds the Bytecode Alliance **WebAssembly Micro Runtime (`WAMR-2.4.6`)** behind pImpl in `src/wasm/wasm_runtime.cpp`. Gameplay systems execute completely sandboxed inside WebAssembly linear memory with **zero host imports**, **zero hardware signal handlers**, and **deterministic execution budgets**.

---

## The WASM Batch Rule (Zero Per-Entity FFI)

Conventional script bindings call into the host engine inside a loop (`get_position(e)`, `set_position(e)`), paying FFI marshaling overhead on every entity. Skolla forbids this completely:

```text
+-----------------------------------------------------------------------------+
| 1. GATHER (Engine -> WASM Linear Memory)                                    |
|    Scan smallest requested EnTT storage -> bulk memcpy contiguous arrays    |
|    (entity_ids, local_transforms, world_transforms, renderables,            |
|     physics_bodies, script_data, input_events, pose_events, ui_events)      |
|    Write 96-byte SkollaWasmFrameContext header                              |
+-----------------------------------------------------------------------------+
                                      |
                                      v
+-----------------------------------------------------------------------------+
| 2. EXECUTE (Single Call Under Budget)                                       |
|    Invoke wasm_system_update(float dt, uint32_t entity_count) ONCE          |
|    Guest iterates dense C/Rust slices directly in its own linear memory     |
|    and appends any structural/audio/UI/camera actions to commands[]         |
+-----------------------------------------------------------------------------+
                                      |
                                      v
+-----------------------------------------------------------------------------+
| 3. SCATTER & DRAIN (WASM Linear Memory -> Engine)                           |
|    Refresh base pointer (safe across guest memory.grow)                     |
|    Scatter ONLY components in write_mask (skipping bit-identical records    |
|    and rejecting non-finite NaN/Inf floats)                                 |
|    Execute emitted SkollaWasmCommand[] records in order                     |
+-----------------------------------------------------------------------------+
```

---

## Execution Modes & Sandboxing

| Mode | Runtime Engine | Budget Counter | Default Budget |
|---|---|---|---|
| **Interpreted Mode** (`is_compiled_mode = 0`) | WAMR Fast Interpreter (`.wasm`) | Executed WASM instructions | `200,000,000` per call |
| **Compiled Mode** (`is_compiled_mode = 1`) | WAMR AOT native code (`.aot` via `tools/skolla_aotc.py`) | Loop iterations + function calls (`skolla.fuel`) | `200,000,000` per call |

### Safety Guarantees

- **Zero Imports**: Modules must not import any external host functions (no WASI, no filesystem, no sockets).
- **Zero Hardware Signal Handlers**: WAMR runs without OS `SIGSEGV` guard-page traps so it never interferes with Unity/Godot crash handlers, Mono/.NET runtimes, or debuggers.
- **Load-Time Budget Enforcement**: For `.wasm` bytecode, the start function, `__post_instantiate`, and `__wasm_call_ctors` are intercepted (`defer_load_hooks`) and executed under the instruction budget, so a broken or malicious module cannot hang `skolla_engine_create()`.
- **Trap Containment**: Traps (out-of-bounds memory, unreachable, integer division by zero, stack overflow, or budget exhaustion) are caught cleanly without crashing the host. An exhausted system is disabled until reloaded (`WasmRuntimeStats::budget_exhausted`), and repeating faults are rate-limited (logged on the 1st and every 600th occurrence).
- **AOT Verification**: In Compiled Mode, `.aot` files are rejected unless they contain the `skolla.aot` custom marker section (`bounds+stack+fuel:1`) stamped by `tools/skolla_aotc.py`. If an `.aot` binary is unusable, the runtime cleanly falls back to its `.wasm` sibling.

---

## Variable-Step vs. Fixed-Step Systems

Each module declares its scheduling stage in `SkollaWasmSystemDesc::flags`:

- **Variable-step** (default): Runs once per `skolla_engine_step(dt)`. Receives all input, pose, and UI events drained by that step.
- **Fixed-step** (`SKOLLA_WASM_FLAG_FIXED_STEP`): Runs inside the 60 Hz fixed physics accumulator. Receives each input and pose event **exactly once** across ticks (everything since the previous fixed tick — if a step runs 2 fixed ticks, the first gets the events and the second gets 0).

---

## Component-Dependency Graph Scheduler (`src/wasm/dependency_graph.cpp`)

Multiple WASM systems can coexist in a single scene (or be merged across additive scene loads). The scheduler automatically resolves execution order into conflict-free `ScheduleWave`s:

1. **Conflict detection (`systems_conflict`)**:
   - Read-Write or Write-Write hazards on overlapping component bits (`read_mask` / `write_mask`).
   - Command emission serialization (`SKOLLA_WASM_FLAG_EMIT_COMMANDS`).
   - **Disjoint archetype optimization**: Two systems writing `ScriptData` with different non-zero `script_kind` tags do **not** conflict on `ScriptData`.
2. **Explicit ordering**: Scene directives `after <name>` and `before <name>` add hard directed edges (cycles are detected and rejected cleanly).
3. **Deterministic tie-breaking**: Remaining component hazards are oriented deterministically by `(priority, load_index)` using incremental transitive closure so tie-breaking never introduces false cycles.
4. **Baked vs. Runtime Schedules**:
   - Offline tools can bake a canonical `skolla_systems.graph` file containing `wave` (variable stage) and `fixed_wave` (fixed stage) lines via `serialize_schedules()`.
   - At load time, `load_or_build_schedule()` validates the baked file (version, exact system bijection, mask parity, conflict-free waves, explicit edges) and falls back automatically to `build_runtime_schedule()` if missing or stale.

---

## Transfer Arena Memory Model

Modules have two ways to host the per-frame `SkollaWasmFrameContext` and component slices:

1. **Host-Allocated Dynamic Arena (Default, Recommended)**: Leave `context_offset = 0` and `arena_offset = 0` in `SkollaWasmSystemDesc`, and export `wasm_system_bind(uint32_t ctx_ptr)`. The host allocates via optional `wasm_alloc`/`wasm_free` exports — or directly via `memory.grow` at the end of linear memory so zero-libc modules work out of the box — and calls `wasm_system_bind` whenever the arena grows.
2. **Guest Static Arena**: Set non-zero `context_offset`, `arena_offset`, and `arena_size` pointing to static buffers inside guest linear memory (no `wasm_system_bind` needed).
