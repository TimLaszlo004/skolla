/**
 * @file meta_engine_c_api.h
 * @brief Public, strict, flat C-ABI boundary of the Meta-Game Engine.
 *
 * The Meta-Engine is a headless, data-oriented C++20 simulation library.
 * A host game engine (Unity, Godot, Unreal) owns the OS process, window,
 * camera, and frame loop, and acts purely as a GPU rasterizer, asset
 * streamer, and raw input forwarder. This header (together with the input
 * and pose payload headers) is the ONLY contract between the two sides.
 *
 * Data flow is strictly one-way:
 *   Raw Player Input + Poses + WASM Systems -> Meta-Engine (headless simulation)
 *     -> Host Game Engine (render only).
 * The Meta-Engine NEVER queries scene state back from the host.
 *
 * Canonical Coordinate System:
 *  - Right-handed, Y-up, meters, forward -Z, counter-clockwise positive
 *    rotations (matches Jolt Physics, glTF 2.0, ozz-animation, and Godot).
 *  - Left-handed hosts (Unity, Unreal) perform the handedness conversion at
 *    their render/input boundary.
 *
 * ABI rules enforced in this header:
 *  - Every struct crossing this boundary is POD and uses fixed-width integer
 *    types only (never size_t, bool, std::string, std::vector).
 *  - Hot-path structs are aligned to 16 bytes for SIMD and Unity Burst
 *    compatibility; sizes and alignments are pinned with compile-time checks.
 *  - There are NO per-entity FFI calls. All per-frame data crosses in a
 *    single call: meta_engine_swap_and_poll(engine, &out_snapshot).
 *  - Every entry point is noexcept and returns explicit MetaResult codes
 *    (or NULL for creation); exceptions never cross the C-ABI boundary.
 *
 * Ownership & lifetime contract (host side):
 *  - The engine owns every buffer pointed to by MetaFrameSnapshot.
 *  - All pointers inside a returned MetaFrameSnapshot remain valid and
 *    immutable until the host's NEXT call to meta_engine_swap_and_poll()
 *    or meta_engine_destroy().
 *  - The host must never free or write through any snapshot pointer.
 */

#ifndef META_ENGINE_C_API_H
#define META_ENGINE_C_API_H

#include <stdint.h>

/* ---------------------------------------------------------------------------
 * ABI version (checked at meta_engine_create via MetaEngineConfig).
 * Increment whenever any public struct layout or function signature changes.
 * ------------------------------------------------------------------------ */
#define META_ENGINE_ABI_VERSION 3u

/* ---------------------------------------------------------------------------
 * Shared-library symbol visibility / DLL export shims.
 * ------------------------------------------------------------------------ */
#ifndef META_API
    #if defined(_WIN32) || defined(__CYGWIN__)
        #if defined(META_ENGINE_BUILDING)
            #define META_API __declspec(dllexport)
        #elif defined(META_ENGINE_STATIC)
            #define META_API
        #else
            #define META_API __declspec(dllimport)
        #endif
    #elif defined(__GNUC__) || defined(__clang__)
        #define META_API __attribute__((visibility("default")))
    #else
        #define META_API
    #endif
#endif

/* ---------------------------------------------------------------------------
 * Portability shims (C++20 and strict ISO C11).
 * ------------------------------------------------------------------------ */
#ifndef META_ALIGNAS
    #if defined(__cplusplus)
        #define META_ALIGNAS(n) alignas(n)
        #define META_ALIGNOF(t) alignof(t)
        #define META_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
    #elif defined(_MSC_VER)
        #define META_ALIGNAS(n) __declspec(align(n))
        #define META_ALIGNOF(t) _Alignof(t)
        #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
            #define META_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
        #else
            #define META_STATIC_ASSERT(cond, msg) typedef char meta_static_assert_##__LINE__[(cond) ? 1 : -1]
        #endif
    #else
        #define META_ALIGNAS(n) __attribute__((aligned(n)))
        #define META_ALIGNOF(t) _Alignof(t)
        #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
            #define META_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
        #else
            #define META_STATIC_ASSERT(cond, msg) typedef char meta_static_assert_##__LINE__[(cond) ? 1 : -1]
        #endif
    #endif
#endif

#ifndef META_NOEXCEPT
    #if defined(__cplusplus)
        #define META_NOEXCEPT noexcept
    #else
        #define META_NOEXCEPT
    #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Explicit error/status codes returned across the C-ABI boundary.
 */
typedef enum MetaResult {
    META_OK                   =  0, /**< Operation succeeded. */
    META_ERR_INVALID_ARGUMENT = -1, /**< Null handle, null pointer, or invalid parameter (e.g. NaN dt). */
    META_ERR_ABI_MISMATCH     = -2, /**< Struct size, event stride, or ABI version mismatch. */
    META_ERR_OUT_OF_MEMORY    = -3, /**< Internal allocation failed. */
    META_ERR_QUEUE_FULL       = -4, /**< Non-blocking ring dropped one or more events. */
    META_ERR_INTERNAL         = -5  /**< Unexpected internal C++ exception caught at boundary. */
} MetaResult;

/**
 * @brief Severity levels forwarded to the optional host log callback.
 */
typedef enum MetaLogLevel {
    META_LOG_LEVEL_INFO  = 0,
    META_LOG_LEVEL_WARN  = 1,
    META_LOG_LEVEL_ERROR = 2
} MetaLogLevel;

/**
 * @brief Host-provided log sink invoked for engine diagnostics.
 *
 * @param level      MetaLogLevel value.
 * @param message    NUL-terminated UTF-8 message (valid only for the duration
 *                   of the callback).
 * @param user_data  Opaque pointer supplied in MetaEngineConfig::log_user_data.
 *
 * @note Thread-safety: may be invoked from any thread that calls into the
 *       engine (including the thread loading it in meta_engine_create) and from
 *       its simulation worker; the callback must be thread-safe and not throw.
 * @note Routing: messages from an engine go to that engine's callback (stderr
 *       if it has none). Messages tied to no engine, such as NULL-handle
 *       misuse, go to the most recently registered callback.
 * @note No engine lock is held during the call. A message logged from inside
 *       the callback goes to stderr instead of re-entering it.
 * @note meta_engine_destroy() waits for calls running on other threads, so do
 *       not call it while holding a lock that the callback acquires.
 */
typedef void (*MetaLogCallback)(uint32_t level, const char* message, void* user_data);

/**
 * @brief Optional engine creation flags (MetaEngineConfig::flags).
 */
typedef enum MetaEngineConfigFlags {
    META_CONFIG_NONE             = 0u,      /**< Default: host drives meta_engine_step() synchronously. */
    /**
     * Spawn a dedicated simulation worker thread internally; meta_engine_step()
     * then returns META_ERR_INVALID_ARGUMENT. The worker publishes at 60 Hz, so
     * faster hosts see 60 Hz motion (per-host-frame interpolation requires the
     * default synchronous mode).
     */
    META_CONFIG_ASYNC_SIM_THREAD = 1u << 0
} MetaEngineConfigFlags;

/**
 * @brief Engine creation parameters passed to meta_engine_create().
 *
 * Always zero-initialize, then set `abi_version = META_ENGINE_ABI_VERSION`
 * and `struct_size = (uint32_t)sizeof(MetaEngineConfig)`.
 *
 * Fields are only ever appended, never reordered: meta_engine_create reads
 * log_callback from a config of another ABI version to report the mismatch.
 */
typedef struct MetaEngineConfig {
    uint32_t        abi_version;        /**< Must equal META_ENGINE_ABI_VERSION. */
    uint32_t        struct_size;        /**< Must equal sizeof(MetaEngineConfig). */
    const char*     project_root_path;  /**< Project root path (NULL = API-driven mode). */
    uint32_t        is_compiled_mode;   /**< Non-zero = Compiled Mode; 0 = Interpreted Mode. */
    uint32_t        flags;              /**< Bitmask of MetaEngineConfigFlags (0 = default sync). */
    MetaLogCallback log_callback;       /**< Optional log sink; NULL falls back to stderr. */
    void*           log_user_data;      /**< Opaque pointer passed to log_callback. */
} MetaEngineConfig;

/**
 * @brief Bitmask values for MetaRenderTransform::flags and MetaRenderBatch::flags.
 */
typedef enum MetaRenderFlags {
    META_RENDER_VISIBLE      = 1u << 0, /**< Entity is visible (only visible entities are flattened). */
    META_RENDER_DIRTY        = 1u << 1, /**< Reserved for future dirty-transform tracking; currently always 0. */
    META_RENDER_CAST_SHADOWS = 1u << 2, /**< Participate in host shadow passes. */
    META_RENDER_SKINNED      = 1u << 3  /**< Has valid bone_offset/bone_count in snapshot->bone_matrices. */
} MetaRenderFlags;

/**
 * @brief Hot path: one dense world-space transform per visible renderable (64 bytes).
 *
 * Sized to exactly one 64-byte CPU cache line (zero cache-line splits) and
 * 16-byte aligned for SIMD and Unity Burst. Stored in right-handed Y-up
 * canonical space and grouped contiguously by MetaRenderBatch so hosts can
 * pack GPU instance buffers without per-entity hashing or intermediate copies.
 */
typedef struct META_ALIGNAS(16) MetaRenderTransform {
    float    px, py, pz;       /**< World position (RH Y-up, meters). */
    float    qx, qy, qz, qw;   /**< World rotation (unit quaternion, Hamilton order). */
    float    sx, sy, sz;       /**< World scale. */
    uint32_t asset_id;         /**< Asset ID into the host engine's asset cache. */
    uint32_t flags;            /**< Bitmask of MetaRenderFlags. */
    uint32_t render_handle;    /**< Stable instance handle announced by META_CMD_INSTANTIATE. */
    uint32_t bone_offset;      /**< Start index into snapshot->bone_matrices (0 if unskinned). */
    uint32_t bone_count;       /**< Bone count in snapshot->bone_matrices (0 if unskinned). */
    uint32_t tint_rgba;        /**< Optional per-instance tint/flash (0xAABBGGRR; 0 = white/untinted). */
} MetaRenderTransform;

/** @brief Bitmask values for MetaCameraState::flags. */
typedef enum MetaCameraFlags {
    META_CAMERA_NONE         = 0u,
    META_CAMERA_ACTIVE       = 1u << 0, /**< Engine owns a valid camera pose; host should apply it. */
    META_CAMERA_ORTHOGRAPHIC = 1u << 1  /**< Orthographic projection (ortho_size) instead of perspective (fov_y_deg). */
} MetaCameraFlags;

/**
 * @brief Hot path: engine-driven camera state (48 bytes, 4-byte aligned).
 *
 * Canonical RH Y-up pose (forward -Z). Left-handed hosts (Unity, Unreal) apply
 * the same Z-mirror conversion as MetaRenderTransform.
 * Kept 4-byte aligned (not 16) so MetaFrameSnapshot stays 8-byte aligned and
 * safe to pass by `ref` from C#/.NET GC heap objects without misaligned movaps.
 */
typedef struct MetaCameraState {
    float    px, py, pz;       /**< Camera world position (RH Y-up, meters). */
    float    fov_y_deg;        /**< Vertical FOV in degrees (perspective mode). */
    float    qx, qy, qz, qw;   /**< Camera world rotation (unit quaternion, Hamilton, forward -Z). */
    float    near_plane;       /**< Near clip plane distance (meters, > 0). */
    float    far_plane;        /**< Far clip plane distance (meters, > near_plane). */
    float    ortho_size;       /**< Orthographic vertical half-extent (meters). */
    uint32_t flags;            /**< Bitmask of MetaCameraFlags. */
} MetaCameraState;

/**
 * @brief Hot path: contiguous slice descriptor for GPU instanced rendering (16 bytes).
 *
 * The engine groups `snapshot->transforms` contiguously by `(asset_id, cast_shadows)`
 * so hosts submit instanced draw calls directly from `transforms + transform_offset`
 * with zero per-entity partitioning or dictionary allocations.
 */
typedef struct META_ALIGNAS(16) MetaRenderBatch {
    uint32_t asset_id;         /**< Asset ID shared by every transform in this slice. */
    uint32_t transform_offset; /**< Start index into snapshot->transforms. */
    uint32_t transform_count;  /**< Number of contiguous transforms in this slice. */
    uint32_t flags;            /**< Batch flags (e.g. META_RENDER_CAST_SHADOWS). */
} MetaRenderBatch;

/**
 * @brief Animation path: one flattened, column-major 4x4 bone matrix (64 bytes).
 *
 * Produced by the ozz-animation evaluator (Phase 4) and referenced by
 * MetaRenderTransform::bone_offset / bone_count.
 */
typedef struct META_ALIGNAS(16) MetaBoneMatrix {
    float m[16];               /**< Column-major mat4, 64 bytes total. */
} MetaBoneMatrix;

/**
 * @brief UI path: one screen-space overlay vertex generated by RmlUi (20 bytes).
 *
 * Colours and every UI texture use PREMULTIPLIED alpha: blend with
 * (ONE, ONE_MINUS_SRC_ALPHA).
 */
typedef struct MetaUIVertex {
    float    x, y;             /**< Screen-space position in pixels (top-left origin). */
    uint32_t rgba;             /**< Packed 32-bit color (0xAABBGGRR), premultiplied alpha. */
    float    u, v;             /**< Texture coordinates. */
} MetaUIVertex;

/**
 * @brief UI path: one draw batch generated by RmlUi (28 bytes).
 */
typedef struct MetaUIDrawCommand {
    uint32_t index_offset;     /**< Start index into snapshot->ui_indices. */
    uint32_t index_count;      /**< Number of indices to draw. */
    uint32_t texture_id;       /**< 0 = untextured, else from CREATE_TEXTURE or REGISTER_ASSET. */
    int32_t  scissor_x;        /**< Scissor rect origin x in pixels. */
    int32_t  scissor_y;        /**< Scissor rect origin y in pixels. */
    int32_t  scissor_w;        /**< Scissor rect width; -1 disables scissoring. */
    int32_t  scissor_h;        /**< Scissor rect height; -1 disables scissoring. */
} MetaUIDrawCommand;

/**
 * @brief Cold path: durable one-way lifecycle, asset, and haptic commands.
 *
 * Commands are delivered on a durable lock-free channel: they are never
 * dropped if meta_engine_step() runs multiple times before polling, and
 * never replayed if meta_engine_swap_and_poll() runs without an intervening step.
 */
typedef enum MetaCommandType {
    META_CMD_REGISTER_ASSET   = 1, /**< handle_id=AssetID, payload=UTF-8 byte offset in string_arena. */
    META_CMD_UNREGISTER_ASSET = 2, /**< handle_id=AssetID. */
    META_CMD_INSTANTIATE      = 3, /**< handle_id=RenderHandle, secondary_id=AssetID. */
    META_CMD_DESTROY          = 4, /**< handle_id=RenderHandle. */
    META_CMD_HAPTIC           = 5, /**< handle_id=device_instance_id, secondary_id=(slot<<16)|amp_u16, payload=duration_ms. */
    /**
     * Upload an engine-generated UI texture (e.g. the font atlas):
     * handle_id=texture_id, secondary_id=(width<<16)|height, payload=byte offset
     * in string_arena of width*height*4 bytes (RGBA8, premultiplied alpha,
     * rows top to bottom). Delivered no later than the first frame drawing it.
     */
    META_CMD_CREATE_TEXTURE   = 6,
    META_CMD_RELEASE_TEXTURE  = 7, /**< handle_id=texture_id from CREATE_TEXTURE. */
    /** UI viewport changed: handle_id=width, secondary_id=height, payload=dp ratio*1000. */
    META_CMD_UI_VIEWPORT      = 8,
    META_CMD_UI_STATE         = 9,  /**< UI focus/hover changed: handle_id=MetaUIStateFlags. */
    /**
     * Play an audio asset registered via REGISTER_ASSET:
     * handle_id=voice_id (0=one-shot, >0=addressable), secondary_id=asset_id,
     * payload=((bus&0xF)<<28)|((play_flags&0xF)<<24)|((pitch_pct&0xFF)<<16)|(vol_u16&0xFFFF),
     * where pitch_pct=100 is 1.0x pitch and vol_u16=65535 is 1.0 volume.
     */
    META_CMD_AUDIO_PLAY       = 10,
    /**
     * Control a playing voice or bus: handle_id=voice_id or MetaAudioBus,
     * secondary_id=MetaAudioControlAction, payload=value*1000 (for volume/pitch).
     */
    META_CMD_AUDIO_CONTROL    = 11,
    /**
     * Set audio bus gain and mute state: handle_id=MetaAudioBus,
     * secondary_id=muted (0 or 1), payload=volume*1000 (0..2000; 1000=1.0).
     */
    META_CMD_AUDIO_BUS_VOLUME = 12,
    /** Host application lifecycle request: handle_id=MetaHostAction (QUIT / RELOAD). */
    META_CMD_HOST_ACTION      = 13
} MetaCommandType;

/** @brief Logical audio mixing bus (META_CMD_AUDIO_PLAY / AUDIO_BUS_VOLUME). */
typedef enum MetaAudioBus {
    META_AUDIO_BUS_MASTER = 0,
    META_AUDIO_BUS_MUSIC  = 1,
    META_AUDIO_BUS_SFX    = 2,
    META_AUDIO_BUS_UI     = 3
} MetaAudioBus;

/** @brief Bitmask flags for META_CMD_AUDIO_PLAY. */
typedef enum MetaAudioPlayFlags {
    META_AUDIO_PLAY_NONE    = 0u,
    META_AUDIO_PLAY_LOOP    = 1u << 0,
    META_AUDIO_PLAY_SPATIAL = 1u << 1
} MetaAudioPlayFlags;

/** @brief Control actions for META_CMD_AUDIO_CONTROL. */
typedef enum MetaAudioControlAction {
    META_AUDIO_STOP       = 0,
    META_AUDIO_PAUSE      = 1,
    META_AUDIO_RESUME     = 2,
    META_AUDIO_SET_VOLUME = 3,
    META_AUDIO_SET_PITCH  = 4,
    META_AUDIO_STOP_BUS   = 5,
    META_AUDIO_PAUSE_BUS  = 6,
    META_AUDIO_RESUME_BUS = 7
} MetaAudioControlAction;

/** @brief Application-level host actions for META_CMD_HOST_ACTION. */
typedef enum MetaHostAction {
    META_HOST_ACTION_QUIT   = 1, /**< Exit the host application (or stop Play mode in editor). */
    META_HOST_ACTION_RELOAD = 2  /**< Destroy and recreate the engine instance from project_root. */
} MetaHostAction;

/**
 * @brief What the UI is doing right now (META_CMD_UI_STATE; all clear until the
 *        first such command). For host-side logic such as camera controls or a
 *        soft keyboard; per-event detail is in MetaInputEvent::ui_flags.
 */
typedef enum MetaUIStateFlags {
    META_UI_POINTER_OVER = 1u << 0, /**< Cursor or a UI touch is on visible/interactive UI. */
    META_UI_TEXT_FOCUS   = 1u << 1, /**< A text field has keyboard focus. */
    META_UI_NAV_FOCUS    = 1u << 2  /**< A menu has focus: the gamepad drives the UI. */
} MetaUIStateFlags;

/**
 * @brief Haptic motor slot packed into the high 16 bits of MetaCommand::secondary_id.
 */
typedef enum MetaHapticSlot {
    META_HAPTIC_LOW_FREQ  = 0, /**< Low-frequency / left rumble motor. */
    META_HAPTIC_HIGH_FREQ = 1, /**< High-frequency / right rumble motor. */
    META_HAPTIC_BOTH      = 2  /**< Both motors / single-actuator VR controller. */
} MetaHapticSlot;

/**
 * @brief Cold path: one lifecycle/asset/haptic command (16 bytes).
 *
 * Variable-size data lives in `string_arena`, referenced by byte offset in
 * `payload`: UTF-8 NUL-terminated asset URIs (REGISTER_ASSET) and raw texture
 * pixels (CREATE_TEXTURE). Haptic commands pack parameters
 * directly into `secondary_id` and `payload` (never into `string_arena`,
 * avoiding unaligned binary reads).
 */
typedef struct MetaCommand {
    uint32_t type;             /**< MetaCommandType value. */
    uint32_t handle_id;        /**< RenderHandle, AssetID, or device_instance_id (HAPTIC). */
    uint32_t secondary_id;     /**< AssetID (INSTANTIATE), or (MetaHapticSlot<<16)|amplitude_u16 (HAPTIC). */
    uint32_t payload;          /**< string_arena offset (REGISTER_ASSET, CREATE_TEXTURE), or see MetaCommandType. */
} MetaCommand;

/**
 * @brief The single per-frame snapshot returned once per frame.
 *
 * All pointers are grouped before scalars so there is zero implicit padding
 * on both 32-bit and 64-bit platforms. Every pointer is owned by the
 * Meta-Engine and remains valid until the host's NEXT call to
 * meta_engine_swap_and_poll() or meta_engine_destroy(). Hosts must check
 * count fields before dereferencing pointers (zero counts may carry NULL).
 */
typedef struct MetaFrameSnapshot {
    const MetaRenderTransform* transforms;        /**< Dense visible transforms, grouped by batch. */
    const MetaRenderBatch*     batches;           /**< Contiguous slices of `transforms` per asset. */
    const MetaBoneMatrix*      bone_matrices;     /**< Flattened bone matrices (animation path). */
    const MetaUIVertex*        ui_vertices;       /**< UI overlay vertex buffer. */
    const uint32_t*            ui_indices;        /**< UI overlay index buffer. */
    const MetaUIDrawCommand*   ui_commands;       /**< UI overlay draw batches, in draw order. */
    const MetaCommand*         commands;          /**< Durable lifecycle/asset/audio/haptic commands. */
    const char*                string_arena;      /**< Command data: UTF-8 strings and texture pixels. */

    MetaCameraState            camera;            /**< Engine-driven active camera (RH Y-up, 48 B). */

    uint64_t                   frame_index;       /**< Monotonic simulation step count (0 before first step). */

    uint32_t                   transform_count;   /**< Number of elements in `transforms`. */
    uint32_t                   batch_count;       /**< Number of elements in `batches`. */
    uint32_t                   bone_matrix_count; /**< Number of elements in `bone_matrices`. */
    uint32_t                   ui_vertex_count;   /**< Number of elements in `ui_vertices`. */
    uint32_t                   ui_index_count;    /**< Number of elements in `ui_indices`. */
    uint32_t                   ui_command_count;  /**< Number of elements in `ui_commands`. */
    uint32_t                   command_count;     /**< Number of elements in `commands`. */
    uint32_t                   string_arena_size; /**< Size of `string_arena` in bytes. */
    float                      sim_time_scale;    /**< Active simulation time scale (0 = paused). */
    uint32_t                   reserved0;         /**< Reserved, 0. */
} MetaFrameSnapshot;

/* ---------------------------------------------------------------------------
 * ABI regression guards: pinned sizes & alignments.
 * ------------------------------------------------------------------------ */
META_STATIC_ASSERT(sizeof(MetaEngineConfig) == 3 * sizeof(void*) + 16,
    "MetaEngineConfig must have zero implicit padding");
META_STATIC_ASSERT(sizeof(MetaRenderTransform) == 64,
    "MetaRenderTransform must stay 64 bytes (1 cache line)");
META_STATIC_ASSERT(META_ALIGNOF(MetaRenderTransform) == 16,
    "MetaRenderTransform must stay 16-byte aligned (SIMD / Burst)");
META_STATIC_ASSERT(sizeof(MetaCameraState) == 48,
    "MetaCameraState must stay 48 bytes");
META_STATIC_ASSERT(META_ALIGNOF(MetaFrameSnapshot) <= 8,
    "MetaFrameSnapshot alignment must stay <= 8 for C#/.NET heap safety");
META_STATIC_ASSERT(sizeof(MetaRenderBatch) == 16,
    "MetaRenderBatch must stay 16 bytes");
META_STATIC_ASSERT(META_ALIGNOF(MetaRenderBatch) == 16,
    "MetaRenderBatch must stay 16-byte aligned");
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
META_STATIC_ASSERT(sizeof(MetaFrameSnapshot) == 8 * sizeof(void*) + 96,
    "MetaFrameSnapshot must have zero implicit padding");

/**
 * @brief Creates a Meta-Engine instance.
 *
 * @param config  Non-NULL configuration struct with `abi_version == META_ENGINE_ABI_VERSION`
 *                and `struct_size == sizeof(MetaEngineConfig)`.
 * @return Opaque engine handle, or NULL on ABI mismatch / allocation failure.
 *         Caller owns the handle and must release it with meta_engine_destroy().
 *
 * @note Thread-safety: any thread. Engines are independent, so one may be
 *       created (e.g. on a loader thread, to add a project at runtime) while
 *       others are stepped and polled. Hand the handle to its stepping thread
 *       with the usual synchronisation (thread join, future, ...).
 * @note A project that fails to load still yields a handle, of an empty engine;
 *       the failure is reported as error-level messages during this call.
 * @note Render handles and asset ids are per engine.
 * @note Memory ownership: heap-allocated internally; caller holds opaque handle.
 */
META_API void* meta_engine_create(const MetaEngineConfig* config) META_NOEXCEPT;

/**
 * @brief Destroys a Meta-Engine instance and frees all snapshot memory.
 *
 * Safe to call with a NULL handle (no-op). All previously returned snapshot
 * pointers become invalid immediately.
 *
 * @note Thread-safety: any thread; must not race with other calls on the same
 *       engine. Calls on other engines may run concurrently.
 */
META_API void meta_engine_destroy(void* engine) META_NOEXCEPT;

/**
 * @brief Forwards a contiguous batch of raw MetaInputEvent records.
 *
 * @param engine        Handle from meta_engine_create().
 * @param input_events  Pointer to contiguous MetaInputEvent array (may be NULL if count == 0).
 * @param count         Number of events in the array (0 is a valid no-op).
 * @param event_stride  Must equal sizeof(MetaInputEvent) (32); guards against ABI drift.
 * @return META_OK on full stage, META_ERR_QUEUE_FULL if any event was dropped,
 *         META_ERR_ABI_MISMATCH on stride mismatch, or META_ERR_INVALID_ARGUMENT.
 *
 * @note Thread-safety: lock-free, any single producer thread, concurrent with
 *       meta_engine_step() and meta_engine_swap_and_poll().
 * @note Memory ownership: caller owns `input_events`; copied before return.
 */
META_API MetaResult meta_engine_push_input(void* engine, const void* input_events,
                                           uint32_t count, uint32_t event_stride) META_NOEXCEPT;

/**
 * @brief Forwards a contiguous batch of 6DOF MetaPoseEvent records (VR/XR/trackers).
 *
 * Poses fed here drive gameplay, physics/IK, and spatial audio inside the
 * simulation. Render-camera late-latching and XR reprojection remain host-side.
 *
 * @param engine       Handle from meta_engine_create().
 * @param pose_events  Pointer to contiguous MetaPoseEvent array (may be NULL if count == 0).
 * @param count        Number of pose events in the array (0 is a valid no-op).
 * @param event_stride Must equal sizeof(MetaPoseEvent) (48); guards against ABI drift.
 * @return META_OK on full stage, META_ERR_QUEUE_FULL if any pose was dropped,
 *         META_ERR_ABI_MISMATCH on stride mismatch, or META_ERR_INVALID_ARGUMENT.
 *
 * @note Thread-safety: lock-free, any single producer thread, concurrent with
 *       meta_engine_step() and meta_engine_swap_and_poll().
 * @note Memory ownership: caller owns `pose_events`; copied before return.
 */
META_API MetaResult meta_engine_push_poses(void* engine, const void* pose_events,
                                           uint32_t count, uint32_t event_stride) META_NOEXCEPT;

/**
 * @brief Advances the headless simulation by one tick and commits the state
 *        snapshot to the lock-free triple-buffer mailbox.
 *
 * @param engine      Handle from meta_engine_create().
 * @param delta_time  Finite, non-negative frame delta in seconds (clamped internally
 *                    to avoid simulation blow-ups; NaN/Inf/negative returns
 *                    META_ERR_INVALID_ARGUMENT).
 * @return META_OK on success, or an explicit MetaResult error code.
 *
 * @note Thread-safety: simulation thread only; safe concurrently with
 *       meta_engine_push_input(), meta_engine_push_poses(), and
 *       meta_engine_swap_and_poll().
 */
META_API MetaResult meta_engine_step(void* engine, float delta_time) META_NOEXCEPT;

/**
 * @brief Acquires the latest committed simulation snapshot and drains all
 *        pending durable lifecycle/asset/haptic commands.
 *
 * THE single per-frame read sync point (no per-entity FFI). Lock-free and
 * wait-free on the host render thread:
 *  - If a new simulation tick was committed, atomically swaps the host read
 *    buffer with the triple-buffer mailbox.
 *  - If no new tick occurred since the last poll, retains the latest read
 *    buffer (never flips backward to stale state) and returns command_count = 0
 *    (never replays commands).
 *
 * @param engine        Handle from meta_engine_create().
 * @param out_snapshot  Non-NULL destination for the snapshot view.
 * @return META_OK on success, or an explicit MetaResult error code. On
 *         META_ERR_OUT_OF_MEMORY, `out_snapshot` holds the current state with
 *         no commands; they stay queued for a later poll.
 *
 * @note Thread-safety: host frame-boundary / render thread only; safe
 *       concurrently with meta_engine_step(), push_input(), and push_poses().
 * @note Memory ownership: engine owns all buffers referenced by `out_snapshot`;
 *       valid until the host's next call to this function or destroy().
 */
META_API MetaResult meta_engine_swap_and_poll(void* engine,
                                              MetaFrameSnapshot* out_snapshot) META_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif /* META_ENGINE_C_API_H */
