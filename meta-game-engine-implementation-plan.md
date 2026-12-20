# Meta-Game Engine: Architecture & Implementation Plan

> **Document Purpose:** This is a strict technical specification and step-by-step implementation plan designed to be executed by an AI coding agent and reviewed by a senior human engineer. Every architectural boundary, memory layout, and performance constraint is explicitly defined. Do not deviate from these constraints without explicit human approval.

---

## 1. Project Overview & Core Philosophy

The **Meta-Game Engine** is a headless, data-oriented C++20 simulation library that decouples game logic, physics, UI layout, animation evaluation, and state management from rendering engines. It exposes a **strict, flat C-ABI boundary** so that any host game engine (Unity, Godot, Unreal) acts purely as a high-speed GPU rasterizer, asset streamer, and raw input forwarder.

### Key Architectural Pillars

1. **Strict One-Way Data Flow:** `Raw Player Input + WASM Systems -> Meta-Engine (Headless Simulation) -> Host Game Engine (Render Only)`. The Meta-Engine must **never** query scene state back from the host game engine.
2. **Dual Execution Modes:**
   * **Interpreted Mode:** Dynamic loading of `.wasm` gameplay systems, hierarchy tree files, `.rml`/`.rcss` UI files, and `.glb` 3D asset references placed next to a generic host engine runner.
   * **Compiled Mode:** Pre-compiled/AOT WASM modules (or natively compiled C++ systems) and precalculated archetype optimization files baked directly into the final build.
3. **Engine-Agnostic Consistency:** Physics (Jolt), UI layout (RmlUi), and skeletal animation evaluation (ozz-animation) are executed entirely inside the Meta-Engine to guarantee identical behavior across Unity, Godot, and Unreal.

---

## 2. Technology Stack & Dependencies

**Language:** C++20 (strictly enforced).\
**Build System:** CMake 3.24+ using `FetchContent` (declarative, zero manual Makefile editing, cross-platform builds for Windows `.dll`, Linux `.so`, macOS `.dylib`).

| Subsystem | Library | Rationale |
| :--- | :--- | :--- |
| **ECS Core** | `EnTT` | Header-only, cache-friendly sparse-set/archetype storage, zero overhead. |
| **Physics** | `Jolt Physics` | High-performance, deterministic-capable, headless C++ physics engine. |
| **UI Layout** | `RmlUi` | HTML/CSS3 Flexbox-like UI that outputs raw 2D vertices, indices, and scissor rects (no browser/CEF). |
| **Animation** | `ozz-animation` | Lightweight C++ runtime for skeletal pose evaluation, blending, and bone matrix generation. |
| **Scripting** | `WAMR` or `Wasmtime` | Embeddable C/C++ WebAssembly runtime supporting both JIT (Interpreted) and AOT (Compiled) modes. |
| **Asset Format** | `glTF 2.0 / .glb` | Standard interchange format for meshes, PBR materials, rigs, and animations (loaded asynchronously by host). |

---

## 3. Repository & Directory Structure

The AI agent must organize the repository cleanly to separate internal C++ implementation from the public C-ABI boundary:

```text
meta-engine/
├── CMakeLists.txt                  # Root declarative build (FetchContent)
├── include/
│   └── meta_engine/
│       └── meta_engine_c_api.h     # PUBLIC C-ABI header (extern "C", POD structs only)
├── src/
│   ├── core/                       # Engine lifecycle, double-buffer manager, threading
│   ├── ecs/                        # EnTT wrapper, Hierarchy tree, Archetype optimizer
│   ├── physics/                    # Jolt Physics integration & fixed-timestep sync
│   ├── animation/                  # ozz-animation evaluation & bone matrix flattening
│   ├── ui/                         # RmlUi backend generating flat vertex/index buffers
│   ├── wasm/                       # WASM runtime host, linear-memory batch sync
│   └── api/                        # Implementation of meta_engine_c_api.h
├── bindings/
│   └── unity/                      # Reference C# wrapper (unsafe pointers + Burst/Instanced rendering)
└── docs/
    └── architecture.md             # High-level diagrams & memory alignment reference
```

---

## 4. Critical Performance Points (Zero-Mistake Zones)

> **WARNING FOR AI AGENT:** Violating any rule in this section will break the engine's performance targets.

### 4.1. No Per-Entity FFI Calls (Host <-> Meta-Engine)

* **NEVER** expose functions like `get_entity_transform(id)` or `set_position(id, x, y, z)` across the C-ABI.
* **MUST** expose a single per-frame sync function: `meta_swap_and_poll(MetaFrameSnapshot* out_snapshot)`.
* All transforms, bone matrices, and UI draw data must be passed as **flat, contiguous, read-only pointers** inside `MetaFrameSnapshot`.

### 4.2. Double-Buffered Lock-Free Frame Snapshots

* Maintain two complete snapshot buffers: `BufferA` and `BufferB`.
* While the host engine reads `ReadBuffer` to render frame $N$, the Meta-Engine worker thread writes frame $N+1$ into `WriteBuffer`.
* Swap pointers atomically at the frame boundary. Zero mutex stalls on the host render thread.

### 4.3. Strict Struct Alignment (`alignas(16)`)

* Every struct crossing the C-ABI must be Plain Old Data (POD), packed predictably, and aligned to 16 bytes for SIMD and Unity Burst compatibility.
* Use fixed-width integer types (`uint32_t`, `uint64_t`, `int32_t`, `float`). **Never** use `size_t`, `bool`, `std::string`, or `std::vector` in the C-ABI header.

### 4.4. WASM Linear-Memory Batch Sync (No Per-Entity WASM Calls)

* **NEVER** invoke a WASM host function inside a per-entity loop.
* Before executing a WASM system:
  1. Copy only the system's declared component arrays (determined by the archetype graph) into a contiguous slice of the WASM module's linear memory.
  2. Call `wasm_system_update(float dt, uint32_t entity_count)` **exactly once**.
  3. Read back mutated component slices and any emitted lifecycle commands (spawn/destroy) in a single bulk pass.

### 4.5. Zero Main-Thread Asset Stalls

* Asset loading (`.glb`, textures) is asynchronous on the host side.
* The Meta-Engine emits `CMD_REGISTER_ASSET(asset_id, uri_hash_or_path)` and immediately continues simulating. It must never block waiting for the host to finish loading a mesh.

---

## 5. Exact C-ABI Data Contracts (`meta_engine_c_api.h`)

The AI agent must implement the following core structs in `include/meta_engine/meta_engine_c_api.h`:

```c
#ifndef META_ENGINE_C_API_H
#define META_ENGINE_C_API_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Hot Path: Dense array of world-space transforms for GPU instancing
typedef struct alignas(16) MetaRenderTransform {
    float px, py, pz;       // World Position
    float qx, qy, qz, qw;   // World Rotation (Quaternion)
    float sx, sy, sz;       // World Scale
    uint32_t asset_id;      // Index into host engine's asset cache
    uint32_t flags;         // Bitmask: visible, dirty, cast_shadows, etc.
} MetaRenderTransform;

// Animation Path: Flat mat4 bone transforms (column-major, 64 bytes)
typedef struct alignas(16) MetaBoneMatrix {
    float m[16];
} MetaBoneMatrix;

// UI Path: Generated directly from RmlUi (screen-space overlay)
typedef struct MetaUIVertex {
    float x, y;
    uint32_t rgba;          // Packed 32-bit color
    float u, v;
} MetaUIVertex;

typedef struct MetaUIDrawCommand {
    uint32_t index_offset;
    uint32_t index_count;
    uint32_t texture_id;
    int32_t scissor_x, scissor_y, scissor_w, scissor_h;
} MetaUIDrawCommand;

// Cold Path: Lifecycle & Asset Streaming Command Queue
typedef enum MetaCommandType {
    META_CMD_REGISTER_ASSET   = 1,
    META_CMD_UNREGISTER_ASSET = 2,
    META_CMD_INSTANTIATE      = 3,
    META_CMD_DESTROY          = 4
} MetaCommandType;

typedef struct MetaCommand {
    uint32_t type;          // MetaCommandType
    uint32_t handle_id;     // RenderHandle or AssetID
    uint32_t secondary_id;  // AssetID for INSTANTIATE
    uint32_t path_offset;   // Offset into snapshot's string arena (for URIs/paths)
} MetaCommand;

// Single Frame Snapshot returned once per frame
typedef struct MetaFrameSnapshot {
    const MetaRenderTransform* transforms;
    uint32_t transform_count;

    const MetaBoneMatrix* bone_matrices;
    uint32_t bone_matrix_count;

    const MetaUIVertex* ui_vertices;
    uint32_t ui_vertex_count;
    const uint32_t* ui_indices;
    uint32_t ui_index_count;
    const MetaUIDrawCommand* ui_commands;
    uint32_t ui_command_count;

    const MetaCommand* commands;
    uint32_t command_count;
    const char* string_arena;
    uint32_t string_arena_size;
} MetaFrameSnapshot;

// Core C-ABI Lifecycle & Sync Functions
void* meta_engine_create(const char* project_root_path, uint32_t is_compiled_mode);
void  meta_engine_destroy(void* engine);
void  meta_engine_push_input(void* engine, const void* input_events, uint32_t count);
void  meta_engine_step(void* engine, float delta_time);
void  meta_engine_swap_and_poll(void* engine, MetaFrameSnapshot* out_snapshot);

#ifdef __cplusplus
}
#endif

#endif // META_ENGINE_C_API_H
```

---

## 6. Code Documentation & Reviewability Standards

Because this codebase is foundational and will undergo thorough human review, the AI agent must adhere strictly to these documentation rules:

1. **Doxygen-Style Docblocks:** Every public class, struct, function, and C-ABI entry point must have a Doxygen comment (`/** ... */`) detailing:
   * Purpose and responsibility.
   * Thread-safety guarantees (e.g., *Main thread only*, *Lock-free worker safe*).
   * Memory ownership (who allocates and who frees).
2. **Inline "Why" Comments:** Complex data-oriented patterns (pointer swaps, SIMD alignment, archetype bitmask sorting, Jolt-to-EnTT syncing) must include concise inline comments explaining *why* the approach was chosen over a naive alternative.
3. **Static Assertions:** Include `static_assert(sizeof(MetaRenderTransform) == 48, ...)` and alignment checks next to all C-ABI structs to catch ABI regressions immediately at compile time.
4. **No Silent Failures:** Log clear, contextual error messages for missing `.glb`/`.wasm` files or malformed hierarchy trees. Do not swallow exceptions across the C-ABI boundary (`noexcept` + error codes).

---

## 7. Phased Implementation Roadmap

### Phase 1: Foundation & C-ABI Bridge (MVP)

* Set up `CMakeLists.txt` with `FetchContent` for `EnTT`.
* Implement `meta_engine_c_api.h`, double-buffered `MetaFrameSnapshot`, and hierarchy-to-world-transform flattening.
* Build a minimal console test harness verifying `meta_swap_and_poll` outputs valid `MetaRenderTransform` arrays.

### Phase 2: Physics Integration (Jolt Physics)

* Integrate Jolt Physics via `FetchContent`.
* Implement fixed-timestep accumulator (`60 Hz` default).
* Implement two-way internal sync: `EnTT (Kinematic/Spawn) -> Jolt -> Step -> EnTT (Dynamic Transforms)`.

### Phase 3: WASM System Execution

* Embed `WAMR` or `Wasmtime`.
* Implement the precalculated archetype/component graph loader (with runtime fallback if the optimization file is absent).
* Implement bulk linear-memory copy, single-call `wasm_system_update`, and command buffer read-back.

### Phase 4: UI & Skeletal Animation

* Integrate `RmlUi` with a custom `RenderInterface` that writes straight into the snapshot's `MetaUIVertex`, `ui_indices`, and `MetaUIDrawCommand` buffers.
* Forward raw mouse/keyboard events from `meta_engine_push_input` to RmlUi.
* Integrate `ozz-animation` to evaluate rigs and append flattened `MetaBoneMatrix` arrays.

### Phase 5: Reference Host Binding (Unity)

* Write a lightweight C# wrapper using `unsafe` pointers and `NativeArrayUnsafeUtility.ConvertExistingDataToNativeArray`.
* Render `MetaRenderTransform` batches via `Graphics.RenderMeshInstanced` using a Burst-compiled job to pack `Matrix4x4` arrays.
* Implement async `.glb` loading (e.g., via `glTFast`) triggered by `META_CMD_REGISTER_ASSET`.