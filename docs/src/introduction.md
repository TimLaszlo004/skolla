# Introduction

**Skolla** is a portable game runtime and tooling project built around the **Skolla Engine** — a passive, headless, data-oriented C++20 simulation library with a strict 6-function C-ABI boundary.

Instead of coupling your game logic, physics, UI, and skeletal animation to a single monolithic engine, Skolla separates **simulation** from **presentation**:

- **The Skolla Engine** owns the entire game simulation: EnTT ECS, hierarchical transforms, deterministic Jolt Physics, sandboxed WebAssembly (WAMR) gameplay systems, headless RmlUi menus/HUDs, and ozz-animation skeletal skinning.
- **Host Game Engines** (Unity, Godot 4, and planned Unreal) act as thin, generic GPU rasterizers, audio players, glTF 2.0 asset loaders, and raw input forwarders. They contain **zero game-specific code**.
- **Game Packages** are portable folders containing a plain-text scene manifest (`skolla_scene.txt`), 3D glTF `.glb` assets, `.wav` audio, `.rml` UI documents, and a sandboxed `wasm32` gameplay module (`game.wasm` or AOT-compiled `game.aot`).

The exact same game package — such as the included 3D top-down **Vampire Survivors** demo — runs identically on Unity and Godot without changing a single line of game or host code.

---

## High-Level System Overview

```text
                       Game Package (Portable Content)
  +----------------------------------------------------------------------+
  | skolla_scene.txt | game.wasm / .aot | ui/*.rml | assets/*.glb | .wav |
  +----------------------------------------------------------------------+
                                    |
                                    v
+--------------------+  Raw Input  +-------------------------------------+  Flat POD   +--------------------+
|  Host Game Engine  |  & 6DOF     |      Skolla Engine (C++20)          |  Snapshot   |  Host Game Engine  |
|  (Unity / Godot /  |  Poses      |                                     |  (Triple    |  (Render & Audio)  |
|   Terminal Mock)   |------------>|  EnTT ECS     | Jolt Physics (60Hz) |  Buffered)  |  GPU Instancing    |
|  Thin Translator   |  Lock-Free  |  WAMR WASM    | RmlUi Headless UI   |------------>|  UI Overlay Quad   |
|  (Zero Game Code)  |  SPSC Ring  |  ozz Skinning | Batch Flattener     |  + Durable  |  Audio & Haptics   |
+--------------------+             +-------------------------------------+  Commands   +--------------------+
          ^                                                                                       |
          |                    STRICT ONE-WAY DATA FLOW: NEVER QUERIES HOST                       |
          +---------------------------------------------------------------------------------------+
```

---

## Core Design Principles

1. **Strictly 6 Exported C-ABI Functions**
   The native shared library (`libskolla_engine.so` / `.dll` / `.dylib`) or static bundle (`libskolla_engine.a`) exports **only** six C11-compatible entry points:
   `skolla_engine_create`, `skolla_engine_destroy`, `skolla_engine_push_input`, `skolla_engine_push_poses`, `skolla_engine_step`, and `skolla_engine_swap_and_poll`.
   All C++ internals (EnTT, Jolt, WAMR, RmlUi, ozz-animation) are hidden with `-fvisibility=hidden` and linker export maps.

2. **Zero Per-Entity FFI**
   All visible transforms, pre-grouped render batches, bone matrices, UI vertex/index buffers, camera state, and durable lifecycle/audio/haptic commands cross the boundary in a **single** `skolla_engine_swap_and_poll()` call per frame.

3. **Sandboxed, Batched WASM Gameplay**
   Gameplay logic is written in Rust, C, or any language targeting `wasm32` with **zero host imports**. Each tick, the engine gathers matching ECS component slices into WASM linear memory in bulk, invokes `wasm_system_update(dt, entity_count)` once, scatters modified components back, and drains deferred commands — all under deterministic execution budgets.

4. **Wait-Free Frame Pipeline**
   Input and 6DOF XR poses enter through cache-line-padded lock-free SPSC rings. Completed simulation frames publish through an atomic triple-buffer mailbox alongside a durable, frame-stamped command channel that never drops or replays lifecycle events.

5. **Canonical Right-Handed Y-Up Space**
   The engine standardizes on right-handed Y-up meters with forward `-Z` (matching Jolt Physics, glTF 2.0, ozz-animation, and Godot). Left-handed hosts like Unity perform a single Burst-compiled Z-mirror conversion at the render boundary.

---

## Repository Layout

| Path | Description |
|---|---|
| `include/skolla_engine/` | Public C11/C++20 ABI headers (`skolla_engine_c_api.h`, `skolla_input_event.h`, `skolla_pose_event.h`) |
| `src/core/` | `SkollaEngine`, triple-buffered `SnapshotManager`, SPSC `InputQueue`, `SimulationWorker`, `WorkerPool`, transactional `scene_loader` |
| `src/ecs/` | EnTT components, physics tags, and cycle-safe `O(1)` root hierarchy propagation & render pose interpolation |
| `src/physics/` | Encapsulated Jolt Physics (`v5.7.0`) deterministic world, compound shapes, kinematic carriers, and CCD |
| `src/wasm/` | Encapsulated WAMR (`v2.4.6`) runtime, linear-memory ABI (`wasm_abi.h`), and component-dependency graph scheduler |
| `src/ui/` | Encapsulated headless RmlUi (`6.2`) backend, embedded 8x8 bitmap font engine, and non-swallowing input router |
| `src/animation/` | Encapsulated ozz-animation (`0.16.0`) runtime, binary `.ozz` validator, and parallel rig evaluator |
| `src/api/` | The 6-symbol `noexcept` C-ABI shim and POSIX/Apple symbol export tables |
| `bindings/unity/` | Generic Unity 6 C# bindings (Burst parallel instanced renderer, glTF `.glb` loader, RmlUi overlay, audio, input) |
| `bindings/godot/` | Generic Godot 4 C# bindings (`MultiMeshInstance3D` renderer, `.glb`/`.wav` loader, RmlUi overlay, audio, input) |
| `cli/` | Zero-dependency Rust CLI (`skolla`) for scaffolding, building, validating, and serving game packages |
| `demos/vampire_survivors/` | Full 3D Vampire Survivors demo package shared identically between Unity and Godot |
| `demo/` | Standalone interactive terminal ASCII mock host (`skolla_demo`) |
| `tools/` | `skolla_aotc.py` wrapper for safe, fuel-instrumented WAMR AOT compilation |
| `tests/` | Phase 1–4 test suites, ISO C11 ABI check, exported-symbol check, and C guest WASM tests |

---

## Viewing This Book

This documentation is a standard [mdBook](https://rust-lang.github.io/mdBook/) stored in `docs/`.

```bash
# Install mdBook (if not already installed)
cargo install mdbook

# Build and serve locally with live reload
mdbook serve docs --open

# Or build static HTML into docs/book/
mdbook build docs
```
