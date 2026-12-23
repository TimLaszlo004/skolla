# Review: Bootstrap Ownership & Multi-Device Input Contract

> **Status:** Findings only. Nothing here is implemented; this document records
> the analysis and the agreed amendment plan for future execution.
> **Date:** 2026-12-23
> **Scope discussed:** `docs/architecture.md`,
> `meta-game-engine-implementation-plan.md`,
> `include/meta_engine/meta_engine_c_api.h`,
> `include/meta_engine/meta_input_event.h`, `bindings/unity/*.cs`

---

## 1. Bootstrap & Ownership: the host wakes up the engine (Option 1)

**Question:** Does the host binding wake up the Meta-Engine (Option 1), or
does the Meta-Engine start as a process that happens to open a GUI host
(Option 2)?

**Conclusion: Option 1 is the declared architecture.** The Meta-Engine has no
process of its own; it is a passive, headless library.

Evidence:

- `meta-game-engine-implementation-plan.md:9` — the Meta-Engine is a
  "headless, data-oriented C++20 simulation **library**" exposing a C-ABI. A
  library cannot start anything; it is woken by calls.
- `meta_engine_c_api.h` — `meta_engine_create(const char* project_root_path,
  uint32_t is_compiled_mode)` is called **by the host**, which supplies the
  project root and the mode flag.
- `bindings/unity/MetaHost.cs:3-10` — "The host-side half of the architecture:
  it owns the engine lifecycle."
- `bindings/unity/MetaUnityDemo.cs:35-49` — Unity's `Start()` boots the engine
  against `StreamingAssets` (Interpreted Mode); every `Update()` drives
  `_host.Frame(dt)` = `push_input -> step -> swap_and_poll`.
- `docs/architecture.md:55-66` — the engine only runs "on the thread that
  calls `step()`"; it has no main thread, loop, or message pump.
- The one-way flow (`docs/architecture.md:8-20`) rules out Option 2
  structurally: the engine never queries the host, never renders, never owns a
  window — it has no way to "start a GUI app".

Concrete boot sequence (compiled Unity project):

```
click -> Unity process boots -> MetaUnityDemo.Start()
      -> meta_engine_create(streamingAssetsPath, compiledMode)
         (interpreted: scene/assets read from disk at create;
          compiled: baked/AOT data consumed)
      -> per frame: push_input -> step -> swap_and_poll -> rasterize
```

**Gap identified:** the docs never state this ownership explicitly. The
amendment plan (Section 4) adds a "Bootstrap & Ownership" section to
`docs/architecture.md`.

---

## 2. Input Handling: consistency across host engines

**Question:** With Option 1, input comes from each host's native input system
(Unity InputSystem, Godot, Unreal RawInput) — will behavior be consistent
across all hosts? Option 2 would let the engine own input and be consistent by
construction.

**Conclusion: consistency is guaranteed by the ABI being the contract, not by
engine-side capture.** Each host binding is a thin *translator* into one
canonical schema:

- `meta_input_event.h:12-14` states it explicitly: "the host converts its
  native input (Unity InputSystem, Godot InputEvents, SDL) into this flat
  layout and pushes a whole frame's events in a single batch."
- The engine only ever sees the 32-byte `MetaInputEvent` POD
  (`meta_input_event.h:66-75`); simulation behavior is identical across hosts
  given the same event batch — same guarantee as physics/UI/animation.

**Why Option 2 does not fit this architecture:** the engine is headless and
windowless (the host owns the window and camera —
`MetaUnityDemo.cs:140-142`). Owning raw OS input would require its own window
or an SDL/Win32/X11 backend grabbing input out from under the host, which
breaks:

- the "host is rasterizer + input forwarder only" split,
- the threading model (`push_input` is called at the host's frame boundary
  into the SPSC ring — `docs/architecture.md:55-66`),
- the library-not-process model (Section 1).

It would also add *two* input stacks per game (host's + engine's) that can
disagree.

---

## 3. Multi-Device Input: capability assessment (controllers, VR, touch, etc.)

**Question:** Can the current input contract support gamepads, VR, and other
non-keyboard/mouse input across all platforms over time?

**Assessment: ~60% there, and the escape hatch already exists.**

What already works:

- **Gamepad:** `device_type = 3` (`meta_input_event.h:35-39`), axes/buttons
  via `code` + `analog_x/y`. Basic but functional.
- **Extensibility by design:** `meta_engine_push_input` takes `const void*`
  *on purpose* — `meta_input_event.h:6-9`: "this keeps the five core C-ABI
  symbols stable while the input event format is allowed to evolve."
- **Spare bytes:** `padding0`/`padding1` (8 bytes, `meta_input_event.h:73-74`)
  are reserved-and-zero, usable for new fields without growing the struct.
- **Threading/perf:** unaffected — batched pushes through the SPSC ring with
  drop+count on overflow; high-rate VR pose streams are just more events per
  batch.

Gaps:

| #  | Gap                                                                 | Fix direction                                                        |
|----|---------------------------------------------------------------------|----------------------------------------------------------------------|
| G1 | **No device instance id** — two gamepads, or VR left/right hands, are indistinguishable. | Repurpose `padding0` as `device_instance_id` (struct stays 32 B).    |
| G2 | **No 6DOF pose support** — VR needs position (3 floats) + quaternion (4 floats) + tracking state; the struct has only 2 analog floats. Touch can map onto mouse initially; VR cannot. | **Agreed:** two structs, two channels (see 4.2).                      |
| G3 | **No canonical button/axis namespace** — keycodes have `MetaKey` (`MetaHost.cs:101`), but gamepad buttons/axes are "host-defined" (`meta_input_event.h:68`). Cross-host drift creeps in exactly here. | Add W3C-Gamepad-aligned canonical enums.                             |
| G4 | **No output path for haptics** — rumble flows engine->host; the only output channel today is the lifecycle command queue. | New command types on the existing queue; keeps command queue the *single* output channel (Zero-Mistake Zone 4). |

---

## 4. Agreed Amendment Plan (deferred — not implemented)

Decisions already made during discussion:

- **Pose ABI:** *two structs, two channels* — keep `MetaInputEvent` at 32 B;
  add a separate pose event + push entry point.
- **Scope:** *docs + header only* — no engine/binding C++ behavior changes;
  engine-side implementation (queue demux by instance id, haptic emission,
  `MetaHost.cs` translator updates) comes in a later phase.

### 4.1 Amend `include/meta_engine/meta_input_event.h`

- Repurpose `padding0` -> `uint32_t device_instance_id` (gamepad #, VR hand
  index, tracker id). `padding1` stays reserved. Struct stays **32 B**;
  existing static_assert untouched.
- Add canonical code namespaces (W3C-Gamepad-aligned):
  - `MetaMouseButton` (primary/secondary/middle/back)
  - `MetaGamepadButton` (south/east/west/north, shoulders, digital triggers,
    select/start/guide, stick clicks, d-pad)
  - `MetaGamepadAxis` (L-stick x/y, R-stick x/y, L/R trigger analog)
  - `MetaVRButton` (trigger, grip, menu, trackpad click, thumbstick click)
- Document touch policy: touchscreens map to `META_INPUT_MOUSE` initially;
  dedicated device type deferred.
- Make the evolution policy explicit: reserved fields are consumed before
  struct growth; bindings and native lib ship together; `const void*` params
  keep the core symbols stable (already the stated intent, now written down).

### 4.2 New `include/meta_engine/meta_pose_event.h`

- `MetaPoseEvent`, POD, `alignas(16)`, **48 B**: `device_instance_id`,
  `pose_slot` (head / left hand / right hand / tracker), position xyz,
  quaternion xyzw, `flags` (tracked / lost / estimated), 4 B padding.
  `static_assert(sizeof == 48)` + alignment assert.
- Declare `void* meta_engine_push_poses(void* engine, const void*
  pose_events, uint32_t count);` in `meta_engine_c_api.h` — the 6th symbol.
  Docblock: separate engine-side SPSC ring, one call per frame at the host's
  VR poll point, merged with the event ring in `step()`. Unimplemented for
  now (declared, not exported until the engine side lands); nothing calls it
  so the build is unaffected.

### 4.3 Haptics on the command queue

- Add `META_CMD_HAPTIC = 5` to `MetaCommandType` in the plan doc's contract
  (`meta-game-engine-implementation-plan.md`, section 5):
  - `handle_id` = device instance id,
  - `secondary_id` = effect slot (0 low-frequency / 1 high-frequency / 2 both),
  - `path_offset` = offset into the string arena holding a 2-float
    `{amplitude (0..1), duration (seconds)}` block.
- The command queue remains the single output channel (Zero-Mistake Zone 4
  preserved).

### 4.4 Update `docs/architecture.md`

- New **"Bootstrap & Ownership"** section (from Section 1 of this review):
  host owns the process, window, and frame loop; the engine is a passive
  library woken at `meta_engine_create`; interpreted mode reads scene/assets
  from disk at create, compiled mode consumes baked data.
- New **"Input Contract"** section (from Sections 2-3): canonical schema,
  per-device code namespaces, instance ids, pose channel, haptic output,
  host-as-translator responsibility, versioning policy.
- Consistency touch-ups:
  - Zero-Mistake Zone 1: "exactly five functions" -> six.
  - Threading table: add `meta_engine_push_poses` row.
  - Memory table: add `MetaPoseEvent | 48 B | 16 B | input | host -> pose ring`.

### 4.5 Update `meta-game-engine-implementation-plan.md` (authoritative, section 5)

- Add `MetaPoseEvent` struct, `meta_engine_push_poses` to the function list,
  and `META_CMD_HAPTIC` to `MetaCommandType`.

### 4.6 Verification (when executed)

- Recompile existing targets (`just build` / CMake); headers are the only code
  touched — existing static_asserts plus the new 48 B one must pass.
- `MetaHost.cs` intentionally untouched this round; the Unity translator for
  instance ids + haptics lands with the engine-side implementation phase.

---

## 5. Open Items

- Haptic parameter encoding via the string arena (2-float POD block) is the
  working choice; revisit if effect metadata grows (e.g., buffered waveforms).
- `pose_slot` enumeration (head / left hand / right hand / tracker) may need
  extension for trackers/mocap; keep slot ids stable once defined.
- Gamepad axis deadzone/curve handling is deliberately left host-side — worth
  pinning down in the Input Contract section so hosts don't diverge
  behaviorally.
- Networked/remote input and input replay determinism were not discussed;
  the canonical batch schema should make replay straightforward later.
