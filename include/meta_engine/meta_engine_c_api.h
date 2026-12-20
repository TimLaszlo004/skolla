/**
 * @file meta_engine_c_api.h
 * @brief Public, strict, flat C-ABI boundary of the Meta-Game Engine.
 *
 * The Meta-Engine is a headless, data-oriented C++20 simulation library.
 * A host game engine (Unity, Godot, Unreal) acts purely as a GPU rasterizer,
 * asset streamer, and raw input forwarder. This header is the *only* contract
 * between the two sides.
 *
 * Data-flow is strictly one-way:
 *   Raw Player Input + WASM Systems -> Meta-Engine (headless simulation)
 *     -> Host Game Engine (render only).
 * The Meta-Engine NEVER queries scene state back from the host.
 *
 * ABI rules enforced in this header (see also: architecture.md):
 *  - Every struct crossing this boundary is POD, uses fixed-width integer
 *    types only (never size_t, bool, std::string, std::vector).
 *  - Hot-path structs are aligned to 16 bytes for SIMD and Unity Burst
 *    compatibility; sizes are pinned with compile-time assertions.
 *  - There are NO per-entity FFI calls. All per-frame data crosses in a
 *    single call: meta_engine_swap_and_poll(MetaFrameSnapshot*).
 *
 * Ownership & lifetime contract (host side):
 *  - The engine owns every buffer pointed to by MetaFrameSnapshot.
 *  - All pointers inside a returned MetaFrameSnapshot remain valid and
 *    immutable until the host's NEXT call to meta_engine_swap_and_poll().
 *    The host must therefore finish reading (rendering) a snapshot before
 *    polling for the next frame (the standard frame-boundary contract).
 *  - The host must never free or write through any snapshot pointer.
 */

#ifndef META_ENGINE_C_API_H
#define META_ENGINE_C_API_H

#include <stdint.h>

/* ---------------------------------------------------------------------------
 * Portability shims.
 * The spec mandates alignas(16), which only exists in C++ and C23. To keep
 * this header valid ISO C11 as well (older MSVC/GCC hosts), route the
 * keyword through a macro: alignas -> _Alignas -> no-op (size asserts still
 * guard layout on compilers without alignment support).
 * ------------------------------------------------------------------------ */
#if defined(__cplusplus)
    /* C++: the spec's alignas keyword, placed by the struct definitions below
     * in the "struct alignas(16) Name" attribute position. */
    #define META_ALIGNAS(n) alignas(n)
    #define META_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
    #define META_ALIGNOF(t) alignof(t)
    /** C++ declarations carry an explicit no-throw guarantee; C has no
     *  noexcept keyword, so the macro collapses to nothing there. */
    #define META_NOEXCEPT noexcept
#elif defined(_MSC_VER)
    /* MSVC C has no alignas; __declspec(align) is the documented equivalent
     * and accepts the same position after the `struct` keyword. */
    #define META_ALIGNAS(n) __declspec(align(n))
    #define META_ALIGNOF(t) _Alignof(t)
    #define META_NOEXCEPT
    #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
        #define META_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
    #else
        #define META_STATIC_ASSERT(cond, msg) typedef char meta_static_assertion_##__LINE__[(cond) ? 1 : -1]
    #endif
#else
    /* GCC/Clang in C mode: _Alignas/alignas are declaration specifiers and
     * cannot legally sit between `struct` and the tag, but the compiler
     * attribute accepts exactly that position in every C standard mode. */
    #define META_ALIGNAS(n) __attribute__((aligned(n)))
    #define META_ALIGNOF(t) _Alignof(t)
    #define META_NOEXCEPT
    #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
        #define META_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
    #else
        #define META_STATIC_ASSERT(cond, msg) typedef char meta_static_assertion_##__LINE__[(cond) ? 1 : -1]
    #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Hot path: one dense world-space transform per renderable entity.
 *
 * Written by the Meta-Engine into a flat, contiguous array so the host can
 * feed it directly to GPU instancing (e.g. Graphics.RenderMeshInstanced)
 * without any per-entity marshalling.
 *
 * Layout: 48 bytes, 16-byte aligned, SIMD friendly (pos/rot/scale are
 * contiguous float triplets). The size is pinned by static assertions below
 * to catch ABI regressions at compile time.
 */
typedef struct META_ALIGNAS(16) MetaRenderTransform {
    float px, py, pz;       /**< World position. */
    float qx, qy, qz, qw;   /**< World rotation (unit quaternion, Hamilton product order). */
    float sx, sy, sz;       /**< World scale (component-wise composition through the hierarchy). */
    uint32_t asset_id;      /**< Index into the host engine's asset cache. */
    uint32_t flags;         /**< Bitmask: bit0 visible, bit1 dirty, bit2 cast_shadows, ... */
} MetaRenderTransform;

/**
 * @brief Animation path: one flattened, column-major 4x4 bone matrix.
 *
 * Produced by the ozz-animation evaluator (Phase 4) and consumed by the host
 * as skinning data. Kept as a raw float[16] so hosts can memcpy it into
 * constant buffers without conversion.
 */
typedef struct META_ALIGNAS(16) MetaBoneMatrix {
    float m[16];            /**< Column-major mat4, 64 bytes total. */
} MetaBoneMatrix;

/**
 * @brief UI path: one screen-space overlay vertex generated by RmlUi (Phase 4).
 *
 * Positions are in UI pixels (top-left origin); color is packed 32-bit RGBA
 * for direct vertex-buffer upload.
 */
typedef struct MetaUIVertex {
    float x, y;             /**< Screen-space position in pixels. */
    uint32_t rgba;          /**< Packed 32-bit color (0xAABBGGRR unless host shader decides otherwise). */
    float u, v;             /**< Texture coordinates. */
} MetaUIVertex;

/**
 * @brief UI path: one draw batch generated by RmlUi (Phase 4).
 *
 * Groups a contiguous index range of MetaUIVertex with a texture binding and
 * a scissor rectangle. Host renders ui_commands in order; scissor values are
 * in pixels, a width/height of -1 means "no scissor clipping".
 */
typedef struct MetaUIDrawCommand {
    uint32_t index_offset;   /**< Start index into the snapshot's ui_indices array. */
    uint32_t index_count;    /**< Number of indices to draw. */
    uint32_t texture_id;     /**< Host-side texture handle (0 = untextured). */
    int32_t scissor_x;       /**< Scissor rect origin x in pixels. */
    int32_t scissor_y;       /**< Scissor rect origin y in pixels. */
    int32_t scissor_w;       /**< Scissor rect width; -1 disables scissoring. */
    int32_t scissor_h;       /**< Scissor rect height; -1 disables scissoring. */
} MetaUIDrawCommand;

/**
 * @brief Cold path: lifecycle & asset streaming command types.
 *
 * Commands are one-way requests the host must honor (e.g. create a render
 * instance, begin async load of an asset). The engine never blocks waiting
 * for the host to finish (zero main-thread asset stalls).
 */
typedef enum MetaCommandType {
    META_CMD_REGISTER_ASSET   = 1, /**< Host: start async load of asset `handle_id`; URI at path_offset. */
    META_CMD_UNREGISTER_ASSET = 2, /**< Host: release asset `handle_id`. */
    META_CMD_INSTANTIATE      = 3, /**< Host: create render instance `handle_id` for asset `secondary_id`. */
    META_CMD_DESTROY         = 4  /**< Host: destroy render instance `handle_id`. */
} MetaCommandType;

/**
 * @brief Cold path: one lifecycle/asset-streaming command (16 bytes).
 *
 * Field meaning depends on `type`; see MetaCommandType. Strings (asset URIs,
 * paths) are never inlined here: they live in the snapshot's string arena
 * and are referenced by byte offset (path_offset) so the host can drain the
 * whole command queue in a single cache-friendly pass.
 */
typedef struct MetaCommand {
    uint32_t type;           /**< MetaCommandType value. */
    uint32_t handle_id;      /**< RenderHandle (INSTANTIATE/DESTROY) or AssetID (REGISTER/UNREGISTER). */
    uint32_t secondary_id;   /**< AssetID for INSTANTIATE; 0 otherwise. */
    uint32_t path_offset;    /**< Byte offset into the snapshot's string arena; 0 if unused. */
} MetaCommand;

/**
 * @brief The single per-frame snapshot returned once per frame.
 *
 * Every pointer is owned by the Meta-Engine, points into the engine's
 * double-buffered frame memory, and stays valid until the host calls
 * meta_engine_swap_and_poll() again. Counts are element counts; zero counts
 * come with a null OR non-null (but empty) pointer - hosts must rely on the
 * count fields only.
 */
typedef struct MetaFrameSnapshot {
    const MetaRenderTransform* transforms;      /**< Dense renderable transforms (hot path). */
    uint32_t transform_count;                  /**< Number of elements in `transforms`. */

    const MetaBoneMatrix* bone_matrices;        /**< Flattened bone matrices (animation path). */
    uint32_t bone_matrix_count;                 /**< Number of elements in `bone_matrices`. */

    const MetaUIVertex* ui_vertices;            /**< UI overlay vertex buffer. */
    uint32_t ui_vertex_count;                   /**< Number of elements in `ui_vertices`. */
    const uint32_t* ui_indices;                 /**< UI overlay index buffer. */
    uint32_t ui_index_count;                    /**< Number of elements in `ui_indices`. */
    const MetaUIDrawCommand* ui_commands;        /**< UI overlay draw batches, in draw order. */
    uint32_t ui_command_count;                  /**< Number of elements in `ui_commands`. */

    const MetaCommand* commands;                /**< Lifecycle/asset-streaming command queue (cold path). */
    uint32_t command_count;                     /**< Number of elements in `commands`. */
    const char* string_arena;                   /**< Opaque byte arena backing MetaCommand::path_offset. */
    uint32_t string_arena_size;                 /**< Size of `string_arena` in bytes. */
} MetaFrameSnapshot;

/* ---------------------------------------------------------------------------
 * ABI regression guards (plan section 6.3): pinned sizes & alignments.
 * ------------------------------------------------------------------------ */
META_STATIC_ASSERT(sizeof(MetaRenderTransform) == 48,
    "MetaRenderTransform must stay 48 bytes; changing it breaks host bindings");
META_STATIC_ASSERT(META_ALIGNOF(MetaRenderTransform) == 16,
    "MetaRenderTransform must stay 16-byte aligned (SIMD / Burst)");
META_STATIC_ASSERT(sizeof(MetaBoneMatrix) == 64,
    "MetaBoneMatrix must stay 64 bytes (one flat column-major mat4)");
META_STATIC_ASSERT(META_ALIGNOF(MetaBoneMatrix) == 16,
    "MetaBoneMatrix must stay 16-byte aligned (SIMD / Burst)");
META_STATIC_ASSERT(sizeof(MetaUIVertex) == 20,
    "MetaUIVertex must stay 20 bytes (5 packed 32-bit words)");
META_STATIC_ASSERT(sizeof(MetaUIDrawCommand) == 28,
    "MetaUIDrawCommand must stay 28 bytes (7 packed 32-bit words)");
META_STATIC_ASSERT(sizeof(MetaCommand) == 16,
    "MetaCommand must stay 16 bytes (4 packed 32-bit words)");
META_STATIC_ASSERT(sizeof(MetaFrameSnapshot) == 112,
    "MetaFrameSnapshot layout must stay stable across platforms");

/**
 * @brief Creates a Meta-Engine instance.
 *
 * @param project_root_path  Filesystem root of the game project (Interpreted
 *                           Mode: directory containing .wasm systems, hierarchy
 *                           tree files, .rml/.rcss UI, .glb references). May
 *                           be NULL for pure API-driven use; a warning is
 *                           logged.
 * @param is_compiled_mode   Non-zero selects Compiled Mode (pre-compiled AOT
 *                           WASM / baked archetype optimization files); zero
 *                           selects Interpreted Mode.
 * @return Opaque engine handle, or NULL on failure (allocation error). The
 *         caller owns the handle and must release it with
 *         meta_engine_destroy(). Never throws across the boundary.
 *
 * @note Thread-safety: main thread only. Not concurrent with any other call
 *       on the same handle.
 * @note Memory ownership: engine is heap-allocated internally; host only
 *       stores the opaque pointer.
 */
void* meta_engine_create(const char* project_root_path, uint32_t is_compiled_mode) META_NOEXCEPT;

/**
 * @brief Destroys a Meta-Engine instance and frees all snapshot memory.
 *
 * Safe to call with a NULL handle (no-op). Never throws.
 *
 * @note Thread-safety: main thread only; must not race with any other call.
 * @note Memory ownership: releases every buffer the host previously received
 *       through meta_engine_swap_and_poll() - those pointers become invalid
 *       immediately.
 */
void meta_engine_destroy(void* engine) META_NOEXCEPT;

/**
 * @brief Forwards a batch of raw input events into the engine.
 *
 * @param engine       Handle from meta_engine_create(); NULL is an ignored,
 *                     logged no-op.
 * @param input_events Pointer to a contiguous array of MetaInputEvent
 *                     (see meta_input_event.h), laid out exactly as declared
 *                     there - this C-ABI is intentionally opaque here so the
 *                     event struct can evolve without re-breaking the core
 *                     entry points.
 * @param count        Number of events in the array; 0 is a valid no-op.
 *
 * Events are staged in a lock-free SPSC queue and consumed in bulk at the
 * next meta_engine_step() - no per-event processing happens on the caller's
 * thread, so this is safe to call from the host's input/render thread.
 *
 * @note Thread-safety: lock-free, any single producer thread, concurrent with
 *       meta_engine_step() on the simulation thread.
 * @note Memory ownership: the caller owns `input_events`; the engine copies
 *       each event into its internal queue before returning.
 */
void meta_engine_push_input(void* engine, const void* input_events, uint32_t count) META_NOEXCEPT;

/**
 * @brief Advances the headless simulation by one frame.
 *
 * Executes, in order: drain the staged input queue, propagate the hierarchy
 * tree (local -> world transforms), and rebuild the write-side frame buffer
 * (flat transform array + lifecycle command queue). The rebuilt snapshot is
 * NOT visible to the host until meta_engine_swap_and_poll() flips the
 * buffers - this is what makes the read side lock-free.
 *
 * @param engine      Handle from meta_engine_create(); NULL is an ignored,
 *                    logged no-op.
 * @param delta_time  Frame delta in seconds. (Physics, when integrated in
 *                    Phase 2, runs on a fixed internal accumulator - this
 *                    value only paces the accumulator.)
 *
 * @note Thread-safety: simulation thread only; must not race with
 *       meta_engine_create/destroy. Concurrent meta_engine_push_input() is
 *       safe (lock-free queue).
 * @note Memory ownership: no host memory is retained after return.
 */
void meta_engine_step(void* engine, float delta_time) META_NOEXCEPT;

/**
 * @brief Publishes the freshly simulated frame and returns its snapshot.
 *
 * THE one-and-only per-frame sync point (plan rule 4.1: no per-entity FFI).
 * Atomically swaps the engine's two frame buffers so the host receives the
 * frame that meta_engine_step() just finished writing, while the engine's
 * next step writes into the buffer the host is about to stop reading. There
 * are no mutexes on this path.
 *
 * @param engine       Handle from meta_engine_create(); NULL is an ignored,
 *                     logged no-op.
 * @param out_snapshot Non-NULL destination for the published snapshot. On a
 *                     NULL argument the call is an ignored, logged no-op and
 *                     no buffer swap happens.
 *
 * The previous snapshot's pointers become write-target memory on the NEXT
 * meta_engine_step(): hosts must finish rendering before their next poll.
 *
 * @note Thread-safety: host frame boundary only (typically the render
 *       thread, once per frame, after meta_engine_step()).
 * @note Memory ownership: the engine owns every buffer referenced by the
 *       snapshot; valid until the next call to this function.
 */
void meta_engine_swap_and_poll(void* engine, MetaFrameSnapshot* out_snapshot) META_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif /* META_ENGINE_C_API_H */
