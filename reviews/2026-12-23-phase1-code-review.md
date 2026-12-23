# Review: Phase 1 Code Review (Bugs & Improvements)

> **Status:** Findings only. None of the fixes below are applied to the repository.
> **Date:** 2026-12-23
> **Reviewed commit:** `7f036be` ("fix phase 1")
> **Scope:** `include/`, `src/`, `tests/`, `demo/`, `bindings/unity/`,
> `CMakeLists.txt`, `justfile`, `docs/`, checked against Phase 1 of
> `meta-game-engine-implementation-plan.md`.

---

## 1. Summary

| #  | Finding                                              | Severity | Evidence            |
|----|------------------------------------------------------|----------|---------------------|
| 1  | Commands can arrive a frame ahead of state           | High     | Reproduced          |
| 2  | No canonical keyboard key codes                      | Medium   | Code reading + grep |
| 3  | Scene float parsing depends on host locale           | Medium   | Reproduced          |
| 4  | UTF-8 BOM rejects the whole scene                    | Medium   | Reproduced          |
| 5  | Heap allocations on every steady-state step          | Medium   | Reproduced          |
| 6  | Shared library exports more than 6 symbols           | Medium   | `nm -D`             |
| 7  | Wave demo jumps when travel speed changes            | Low      | Reproduced          |
| 8  | Log sink is global; create errors bypass callback    | Low      | Code reading        |
| 9  | `META_RENDER_DIRTY` is documented but never set      | Low      | Code reading        |
| 10 | Root rotations are not normalized                    | Low      | Code reading        |
| 11 | Unity binding issues (input, exceptions, demo scene) | Low      | Code reading        |
| 12 | Non-ASCII project paths on Windows                   | Low      | Not tested          |
| 13 | Test coverage gaps                                   | Low      | Code reading        |

Suggested order: fix 1-4 before starting Phase 2.

---

## 2. Verification Baseline

- Debug builds with `META_ENABLE_ASAN` and `META_ENABLE_TSAN` (g++ 15.2.0): no
  compiler warnings, all 3 CTest tests pass in both.
- A Release build was used for the repro programs and the symbol check.
- Repro programs lived in `/tmp/opencode` and are not part of the repository.
- **Not verified:** the Unity C# was not compiled, and nothing was tested on
  Windows.

---

## 3. Findings

### 3.1 Commands can arrive a frame ahead of state (High)

**Where:** `src/core/snapshot_manager.cpp:98-110` (publish), `:114-158` (poll).

**Problem:** `poll()` first acquires the state buffer and then drains the
command chain. The simulation can commit in between:

1. `poll()` acquires state frame N.
2. The simulation thread commits N+1 (pushes commands, flips the mailbox).
3. `poll()` drains the commands of N+1.

The host then receives `DESTROY` or `UNREGISTER_ASSET` for something that frame
N's transforms still reference.

**Impact:** only threaded use (simulation thread + render thread). The public
header declares this supported and Phase 2 plans to use it. The current Unity
host and terminal demo are single-threaded and unaffected.

**Why TSan misses it:** it is an ordering error, not a data race.

**Repro:** a simulation thread creates and destroys entities while a host thread
polls and checks:

```cpp
for (uint32_t i = 0; i < s.command_count; ++i)
    if (s.commands[i].type == META_CMD_DESTROY) dead.insert(s.commands[i].handle_id);
for (uint32_t i = 0; i < s.transform_count; ++i)
    if (dead.count(s.transforms[i].render_handle)) { ++violations; break; }
```

Result: 102,443 violating polls out of 2,742,686.

**Fix:**

- Store `frame_index` in each `CommandChunk` in `commit_write()`.
- In `poll()`, append stolen chunks to a host-owned FIFO and release only those
  with `chunk->frame <= buffers_[read_idx_].snapshot.frame_index`.
- Delete any still-held chunks in `~SnapshotManager()`.

This is safe because `commit_write()` publishes a chunk before flipping the
mailbox, so every chunk for frames up to N is visible once frame N has been
acquired. A rough version on a scratch copy gave 0 violations in 3,777,393
polls (it did not include the destructor cleanup).

### 3.2 No canonical keyboard key codes (Medium)

**Where:** `include/meta_engine/meta_input_event.h:154`,
`src/core/demo_systems.h:22-31`, `demo/terminal_demo.cpp:271`.

**Problem:** mouse, gamepad, and VR have public enums, but keyboard codes exist
only in the internal `demo_systems.h` and the C# binding (`MetaKey`). The
terminal demo sends `17/30/31/32` for W/A/S/D while the engine expects `1-4`, so
its forwarded input does nothing.

**Fix:** add a `MetaKeyCode` enum to the public header and use it in the engine
and every host. This does not change any struct layout.

### 3.3 Scene float parsing depends on host locale (Medium)

**Where:** `src/core/scene_loader.cpp:70`.

**Problem:** `std::strtof` follows `LC_NUMERIC`. Under `hu_HU.UTF-8`,
`pos 1.5 0 0` is rejected and the whole scene is rolled back (0 entities instead
of 1). This happens only if the host process calls `setlocale`.

**Fix:** use `std::from_chars` for floats, as `parse_u32` already does for
integers. Keep the `std::isfinite` check.

### 3.4 UTF-8 BOM rejects the whole scene (Medium)

**Where:** `src/core/scene_loader.cpp:119-121`.

**Problem:** a BOM becomes part of the first token, even in front of a `#`
comment, so the line is treated as an unknown directive and the load aborts.

**Fix:** strip `EF BB BF` from the first line before tokenizing.

### 3.5 Heap allocations on every steady-state step (Medium)

**Where:** `src/core/engine.cpp:262-285`.

**Problem:** `batch_lookup_.clear()` followed by `emplace` allocates a new map
node per batch on every step. Measured: 1,000 allocations in 100 frames with 10
batches. This contradicts the "zero steady-state heap traffic" comment at
`src/core/engine.h:151`.

**Fix:** use a reused flat or sorted vector for the batch lookup, or keep the
map across frames and only reset the counts.

### 3.6 Shared library exports more than 6 symbols (Medium)

**Where:** `CMakeLists.txt:83-98`.

**Problem:** `nm -D --defined-only libmeta_engine.so` shows the 6 `meta_engine_*`
functions plus weak `std::` template and typeinfo symbols. Hidden visibility
does not cover these. The plan requires that only the 6 C-ABI symbols are
exported.

**Fix:** add a linker version script and a CTest check based on `nm`:

```
{ global: meta_engine_*; local: *; };
```

`tests/c_abi_compile_check.c:82` prints "6 exported symbols verified" but only
proves that the symbols link, not that nothing else is exported.

### 3.7 Wave demo jumps when travel speed changes (Low)

**Where:** `src/core/demo_systems.cpp:59-60`.

**Problem:** the phase is computed as `time * travel_speed`, so a speed change
is multiplied by the elapsed time. After 10 minutes, one frame of `D` shifts the
phase by about 10 rad (measured height `-1.114` -> `1.167`).

**Fix:** accumulate `phase += travel_speed * dt` and wrap it.

### 3.8 Log sink is global; create errors bypass callback (Low)

**Where:** `src/core/log.cpp:31-46`, `src/core/engine.cpp:29-31`,
`src/api/meta_engine_c_api.cpp:30-39`.

**Problems:**

- Multiple engines overwrite each other's callback. Two engines with the same
  `(callback, user_data)` pair, as two Unity `MetaHost` instances would have,
  lose the sink when either one is destroyed.
- ABI version and struct size errors from `meta_engine_create` are logged before
  `set_sink`, so they never reach the callback supplied in that config.

**Fix:** make the sink per engine, or document it as process-global and
reference-count it. Report create-time errors to `config->log_callback` when the
config is trustworthy enough to read it.

### 3.9 `META_RENDER_DIRTY` is documented but never set (Low)

**Where:** `include/meta_engine/meta_engine_c_api.h:164`.

**Problem:** a host that relies on the flag would skip transform updates.

**Fix:** implement it, or document it as reserved.

### 3.10 Root rotations are not normalized (Low)

**Where:** `src/ecs/hierarchy.cpp:154`.

**Problem:** roots copy `LocalTransform` verbatim. A non-unit root quaternion
reaches the host and distorts child positions, because `compose()` rotates with
the unnormalized parent rotation. Only internal code can set rotations today;
this matters once WASM writes transforms (Phase 3).

**Fix:** normalize the root rotation during propagation.

### 3.11 Unity binding issues (Low)

**Where:** `bindings/unity/MetaHost.cs:208-249` and `:267-316`.

- `ForwardKeyboard()` sends `PRESS` every frame a key is held and never sends
  `RELEASE`. Use edge events (and `REPEAT` only for key repeat).
- An exception in an asset or haptic handler aborts `ProcessCommands()`. The
  rest of that batch is lost for good, because commands are never replayed.
  Catch per command.
- There is no `meta_scene.txt` in the repository for the Unity demo to load.

### 3.12 Non-ASCII project paths on Windows (Low, not tested)

**Where:** `src/core/scene_loader.cpp:102`.

**Problem:** Unity passes a UTF-8 path, but `std::ifstream` on Windows will
likely interpret a narrow path in the ANSI code page and fail on non-ASCII
folder names.

**Fix:** build a `std::filesystem::path` from the UTF-8 string.

### 3.13 Test coverage gaps (Low)

- The multithreaded stress test (`tests/test_phase1.cpp:389-481`) does not check
  that transforms never reference a destroyed handle, so it misses 3.1.
- No test covers the exported symbol list (3.6), a BOM (3.4), or a
  comma-decimal locale (3.3).
