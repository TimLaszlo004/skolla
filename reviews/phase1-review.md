# Phase 1 Code Review

Scope: Phase 1 of `meta-game-engine-implementation-plan.md` (core engine, snapshot manager, SPSC queues, hierarchy, scene loader, C-ABI, Unity binding).

## Summary

No correctness bugs found in the core. A fresh Debug build compiles without warnings and `meta_phase1_tests` passes. ASan and TSan builds were not run for this review.

## Verified as correct

- **Snapshot manager:** triple-buffer handoff, `frame_index` hold-back of commands, LIFO-to-FIFO chunk reversal.
- **SPSC queue:** cached head/tail cursors, wrap-around `memcpy`.
- **Flatten path:** bucket reactivation, single-bucket swap fast path.
- **Hierarchy:** cycle check, re-parenting, iterative subtree collection.
- **Scene loader:** parse-all-then-commit rollback.
- **Unity binding:** RH to LH quaternion and position mirror.

## Findings (most relevant first)

### 1. Constructor-throw leaks a log sink (`src/core/engine.cpp:23-35`)

The constructor calls `log::register_sink` and then `try_load_project_scene_()`, which can throw (for example `bad_alloc` while parsing the scene). If it throws, `~MetaEngine` never runs, so the sink stays registered with a callback and `user_data` the host will soon free. Later logs from any engine then go through that dangling callback.

Fix: register the sink last, or wrap the scene load in try/catch and unregister before rethrowing.

### 2. Log mutex held during host callback (`src/core/log.cpp`, `emit` and `emit_to`)

If the host callback logs, or creates or destroys an engine, it deadlocks on the non-recursive `std::mutex`.

Fix: copy the sink entry under the lock, release it, then call the callback. That makes unregistering while a callback runs racy, so the registration lifetime needs handling too.

### 3. Process-global sink routing (`src/core/log.cpp`)

`emit` always uses `g_sinks.back()`, so with two engines, engine A's logs go to engine B's callback. Probably acceptable for now; worth a doc note.

### 4. Create-time size check (`src/api/meta_engine_c_api.cpp`)

- `abi_version` is read before `struct_size` is validated. If a host passes a much smaller struct, that read goes past the end of the struct. Reading only `struct_size` first is safe.
- The `struct_size >= sizeof` check before reading the callback is looser than the later `!=` check. Cosmetic.

### 5. Unity keyboard forwarding (`bindings/unity/MetaHost.cs`, `ForwardKeyboard`)

The result of `meta_engine_push_input` is ignored (`QUEUE_FULL`), and `InputsForwarded` is incremented regardless. A dropped Release event leaves `held_mask` stuck on that key.

Options: clear `held_mask` in the engine after a drop, or have the host resend key state.

### 6. Minor

- `batch_lookup_` and `batch_buckets_` never shrink; they grow with every distinct `asset_id` ever seen.
- The scene loader does not reject duplicate `asset` ids.
- The scene loader joins multi-token URIs with single spaces, collapsing runs of whitespace.
- Stats counters are `uint32_t` and will wrap in long sessions.
- `DemoState::time` appears unused.

## Recommendation

Fix items 1 and 2 before Phase 2 adds more subsystems that log.
