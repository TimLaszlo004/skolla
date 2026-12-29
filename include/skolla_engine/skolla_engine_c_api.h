/**
 * @file skolla_engine_c_api.h
 * @brief Public, strict, flat C-ABI boundary of the Skolla-Game Engine.
 *
 * The Skolla is a headless, data-oriented C++20 simulation library.
 * A host game engine (Unity, Godot, Unreal) owns the OS process, window,
 * camera, and frame loop, and acts purely as a GPU rasterizer, asset
 * streamer, and raw input forwarder. This header (together with the input
 * and pose payload headers) is the ONLY contract between the two sides.
 *
 * Data flow is strictly one-way:
 *   Raw Player Input + Poses + WASM Systems -> Skolla (headless simulation)
 *     -> Host Game Engine (render only).
 * The Skolla NEVER queries scene state back from the host.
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
 *    single call: skolla_engine_swap_and_poll(engine, &out_snapshot).
 *  - Every entry point is noexcept and returns explicit SkollaResult codes
 *    (or NULL for creation); exceptions never cross the C-ABI boundary.
 *
 * Ownership & lifetime contract (host side):
 *  - The engine owns every buffer pointed to by SkollaFrameSnapshot.
 *  - All pointers inside a returned SkollaFrameSnapshot remain valid and
 *    immutable until the host's NEXT call to skolla_engine_swap_and_poll()
 *    or skolla_engine_destroy().
 *  - The host must never free or write through any snapshot pointer.
 */

#ifndef SKOLLA_ENGINE_C_API_H
#define SKOLLA_ENGINE_C_API_H

#include <stdint.h>

/* ---------------------------------------------------------------------------
 * ABI version (checked at skolla_engine_create via SkollaEngineConfig).
 * Increment whenever any public struct layout or function signature changes.
 * ------------------------------------------------------------------------ */
#define SKOLLA_ENGINE_ABI_VERSION 3u

/* ---------------------------------------------------------------------------
 * Shared-library symbol visibility / DLL export shims.
 * ------------------------------------------------------------------------ */
#ifndef SKOLLA_API
    #if defined(_WIN32) || defined(__CYGWIN__)
        #if defined(SKOLLA_ENGINE_BUILDING)
            #define SKOLLA_API __declspec(dllexport)
        #elif defined(SKOLLA_ENGINE_STATIC)
            #define SKOLLA_API
        #else
            #define SKOLLA_API __declspec(dllimport)
        #endif
    #elif defined(__GNUC__) || defined(__clang__)
        #define SKOLLA_API __attribute__((visibility("default")))
    #else
        #define SKOLLA_API
    #endif
#endif

/* ---------------------------------------------------------------------------
 * Portability shims (C++20 and strict ISO C11).
 * ------------------------------------------------------------------------ */
#ifndef SKOLLA_ALIGNAS
    #if defined(__cplusplus)
        #define SKOLLA_ALIGNAS(n) alignas(n)
        #define SKOLLA_ALIGNOF(t) alignof(t)
        #define SKOLLA_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
    #elif defined(_MSC_VER)
        #define SKOLLA_ALIGNAS(n) __declspec(align(n))
        #define SKOLLA_ALIGNOF(t) _Alignof(t)
        #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
            #define SKOLLA_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
        #else
            #define SKOLLA_STATIC_ASSERT(cond, msg) typedef char skolla_static_assert_##__LINE__[(cond) ? 1 : -1]
        #endif
    #else
        #define SKOLLA_ALIGNAS(n) __attribute__((aligned(n)))
        #define SKOLLA_ALIGNOF(t) _Alignof(t)
        #if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
            #define SKOLLA_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
        #else
            #define SKOLLA_STATIC_ASSERT(cond, msg) typedef char skolla_static_assert_##__LINE__[(cond) ? 1 : -1]
        #endif
    #endif
#endif

#ifndef SKOLLA_NOEXCEPT
    #if defined(__cplusplus)
        #define SKOLLA_NOEXCEPT noexcept
    #else
        #define SKOLLA_NOEXCEPT
    #endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Explicit error/status codes returned across the C-ABI boundary.
 */
typedef enum SkollaResult {
    SKOLLA_OK                   =  0, /**< Operation succeeded. */
    SKOLLA_ERR_INVALID_ARGUMENT = -1, /**< Null handle, null pointer, or invalid parameter (e.g. NaN dt). */
    SKOLLA_ERR_ABI_MISMATCH     = -2, /**< Struct size, event stride, or ABI version mismatch. */
    SKOLLA_ERR_OUT_OF_MEMORY    = -3, /**< Internal allocation failed. */
    SKOLLA_ERR_QUEUE_FULL       = -4, /**< Non-blocking ring dropped one or more events. */
    SKOLLA_ERR_INTERNAL         = -5  /**< Unexpected internal C++ exception caught at boundary. */
} SkollaResult;

/**
 * @brief Severity levels forwarded to the optional host log callback.
 */
typedef enum SkollaLogLevel {
    SKOLLA_LOG_LEVEL_INFO  = 0,
    SKOLLA_LOG_LEVEL_WARN  = 1,
    SKOLLA_LOG_LEVEL_ERROR = 2
} SkollaLogLevel;

/**
 * @brief Host-provided log sink invoked for engine diagnostics.
 *
 * @param level      SkollaLogLevel value.
 * @param message    NUL-terminated UTF-8 message (valid only for the duration
 *                   of the callback).
 * @param user_data  Opaque pointer supplied in SkollaEngineConfig::log_user_data.
 *
 * @note Thread-safety: may be invoked from any thread that calls into the
 *       engine (including the thread loading it in skolla_engine_create) and from
 *       its simulation worker; the callback must be thread-safe and not throw.
 * @note Routing: messages from an engine go to that engine's callback (stderr
 *       if it has none). Messages tied to no engine, such as NULL-handle
 *       misuse, go to the most recently registered callback.
 * @note No engine lock is held during the call. A message logged from inside
 *       the callback goes to stderr instead of re-entering it.
 * @note skolla_engine_destroy() waits for calls running on other threads, so do
 *       not call it while holding a lock that the callback acquires.
 */
typedef void (*SkollaLogCallback)(uint32_t level, const char* message, void* user_data);

/**
 * @brief Optional engine creation flags (SkollaEngineConfig::flags).
 */
typedef enum SkollaEngineConfigFlags {
    SKOLLA_CONFIG_NONE             = 0u,      /**< Default: host drives skolla_engine_step() synchronously. */
    /**
     * Spawn a dedicated simulation worker thread internally; skolla_engine_step()
     * then returns SKOLLA_ERR_INVALID_ARGUMENT. The worker publishes at 60 Hz, so
     * faster hosts see 60 Hz motion (per-host-frame interpolation requires the
     * default synchronous mode).
     */
    SKOLLA_CONFIG_ASYNC_SIM_THREAD = 1u << 0
} SkollaEngineConfigFlags;

/**
 * @brief Engine creation parameters passed to skolla_engine_create().
 *
 * Always zero-initialize, then set `abi_version = SKOLLA_ENGINE_ABI_VERSION`
 * and `struct_size = (uint32_t)sizeof(SkollaEngineConfig)`.
 *
 * Fields are only ever appended, never reordered: skolla_engine_create reads
 * log_callback from a config of another ABI version to report the mismatch.
 */
typedef struct SkollaEngineConfig {
    uint32_t        abi_version;        /**< Must equal SKOLLA_ENGINE_ABI_VERSION. */
    uint32_t        struct_size;        /**< Must equal sizeof(SkollaEngineConfig). */
    const char*     project_root_path;  /**< Project root path (NULL = API-driven mode). */
    uint32_t        is_compiled_mode;   /**< Non-zero = Compiled Mode; 0 = Interpreted Mode. */
    uint32_t        flags;              /**< Bitmask of SkollaEngineConfigFlags (0 = default sync). */
    SkollaLogCallback log_callback;       /**< Optional log sink; NULL falls back to stderr. */
    void*           log_user_data;      /**< Opaque pointer passed to log_callback. */
} SkollaEngineConfig;

/**
 * @brief Bitmask values for SkollaRenderTransform::flags and SkollaRenderBatch::flags.
 */
typedef enum SkollaRenderFlags {
    SKOLLA_RENDER_VISIBLE      = 1u << 0, /**< Entity is visible (only visible entities are flattened). */
    SKOLLA_RENDER_DIRTY        = 1u << 1, /**< Reserved for future dirty-transform tracking; currently always 0. */
    SKOLLA_RENDER_CAST_SHADOWS = 1u << 2, /**< Participate in host shadow passes. */
    SKOLLA_RENDER_SKINNED      = 1u << 3  /**< Has valid bone_offset/bone_count in snapshot->bone_matrices. */
} SkollaRenderFlags;

/**
 * @brief Hot path: one dense world-space transform per visible renderable (64 bytes).
 *
 * Sized to exactly one 64-byte CPU cache line (zero cache-line splits) and
 * 16-byte aligned for SIMD and Unity Burst. Stored in right-handed Y-up
 * canonical space and grouped contiguously by SkollaRenderBatch so hosts can
 * pack GPU instance buffers without per-entity hashing or intermediate copies.
 */
typedef struct SKOLLA_ALIGNAS(16) SkollaRenderTransform {
    float    px, py, pz;       /**< World position (RH Y-up, meters). */
    float    qx, qy, qz, qw;   /**< World rotation (unit quaternion, Hamilton order). */
    float    sx, sy, sz;       /**< World scale. */
    uint32_t asset_id;         /**< Asset ID into the host engine's asset cache. */
    uint32_t flags;            /**< Bitmask of SkollaRenderFlags. */
    uint32_t render_handle;    /**< Stable instance handle announced by SKOLLA_CMD_INSTANTIATE. */
    uint32_t bone_offset;      /**< Start index into snapshot->bone_matrices (0 if unskinned). */
    uint32_t bone_count;       /**< Bone count in snapshot->bone_matrices (0 if unskinned). */
    uint32_t tint_rgba;        /**< Optional per-instance tint/flash (0xAABBGGRR; 0 = white/untinted). */
} SkollaRenderTransform;

/** @brief Bitmask values for SkollaCameraState::flags. */
typedef enum SkollaCameraFlags {
    SKOLLA_CAMERA_NONE         = 0u,
    SKOLLA_CAMERA_ACTIVE       = 1u << 0, /**< Engine owns a valid camera pose; host should apply it. */
    SKOLLA_CAMERA_ORTHOGRAPHIC = 1u << 1  /**< Orthographic projection (ortho_size) instead of perspective (fov_y_deg). */
} SkollaCameraFlags;

/**
 * @brief Hot path: engine-driven camera state (48 bytes, 4-byte aligned).
 *
 * Canonical RH Y-up pose (forward -Z). Left-handed hosts (Unity, Unreal) apply
 * the same Z-mirror conversion as SkollaRenderTransform.
 * Kept 4-byte aligned (not 16) so SkollaFrameSnapshot stays 8-byte aligned and
 * safe to pass by `ref` from C#/.NET GC heap objects without misaligned movaps.
 */
typedef struct SkollaCameraState {
    float    px, py, pz;       /**< Camera world position (RH Y-up, meters). */
    float    fov_y_deg;        /**< Vertical FOV in degrees (perspective mode). */
    float    qx, qy, qz, qw;   /**< Camera world rotation (unit quaternion, Hamilton, forward -Z). */
    float    near_plane;       /**< Near clip plane distance (meters, > 0). */
    float    far_plane;        /**< Far clip plane distance (meters, > near_plane). */
    float    ortho_size;       /**< Orthographic vertical half-extent (meters). */
    uint32_t flags;            /**< Bitmask of SkollaCameraFlags. */
} SkollaCameraState;

/**
 * @brief Hot path: contiguous slice descriptor for GPU instanced rendering (16 bytes).
 *
 * The engine groups `snapshot->transforms` contiguously by `(asset_id, cast_shadows)`
 * so hosts submit instanced draw calls directly from `transforms + transform_offset`
 * with zero per-entity partitioning or dictionary allocations.
 */
typedef struct SKOLLA_ALIGNAS(16) SkollaRenderBatch {
    uint32_t asset_id;         /**< Asset ID shared by every transform in this slice. */
    uint32_t transform_offset; /**< Start index into snapshot->transforms. */
    uint32_t transform_count;  /**< Number of contiguous transforms in this slice. */
    uint32_t flags;            /**< Batch flags (e.g. SKOLLA_RENDER_CAST_SHADOWS). */
} SkollaRenderBatch;

/**
 * @brief Animation path: one flattened, column-major 4x4 bone matrix (64 bytes).
 *
 * Produced by the ozz-animation evaluator (Phase 4) and referenced by
 * SkollaRenderTransform::bone_offset / bone_count.
 */
typedef struct SKOLLA_ALIGNAS(16) SkollaBoneMatrix {
    float m[16];               /**< Column-major mat4, 64 bytes total. */
} SkollaBoneMatrix;

/**
 * @brief UI path: one screen-space overlay vertex generated by RmlUi (20 bytes).
 *
 * Colours and every UI texture use PREMULTIPLIED alpha: blend with
 * (ONE, ONE_MINUS_SRC_ALPHA).
 */
typedef struct SkollaUIVertex {
    float    x, y;             /**< Screen-space position in pixels (top-left origin). */
    uint32_t rgba;             /**< Packed 32-bit color (0xAABBGGRR), premultiplied alpha. */
    float    u, v;             /**< Texture coordinates. */
} SkollaUIVertex;

/**
 * @brief UI path: one draw batch generated by RmlUi (28 bytes).
 */
typedef struct SkollaUIDrawCommand {
    uint32_t index_offset;     /**< Start index into snapshot->ui_indices. */
    uint32_t index_count;      /**< Number of indices to draw. */
    uint32_t texture_id;       /**< 0 = untextured, else from CREATE_TEXTURE or REGISTER_ASSET. */
    int32_t  scissor_x;        /**< Scissor rect origin x in pixels. */
    int32_t  scissor_y;        /**< Scissor rect origin y in pixels. */
    int32_t  scissor_w;        /**< Scissor rect width; -1 disables scissoring. */
    int32_t  scissor_h;        /**< Scissor rect height; -1 disables scissoring. */
} SkollaUIDrawCommand;

/**
 * @brief Cold path: durable one-way lifecycle, asset, and haptic commands.
 *
 * Commands are delivered on a durable lock-free channel: they are never
 * dropped if skolla_engine_step() runs multiple times before polling, and
 * never replayed if skolla_engine_swap_and_poll() runs without an intervening step.
 */
typedef enum SkollaCommandType {
    SKOLLA_CMD_REGISTER_ASSET   = 1, /**< handle_id=AssetID, payload=UTF-8 byte offset in string_arena. */
    SKOLLA_CMD_UNREGISTER_ASSET = 2, /**< handle_id=AssetID. */
    SKOLLA_CMD_INSTANTIATE      = 3, /**< handle_id=RenderHandle, secondary_id=AssetID. */
    SKOLLA_CMD_DESTROY          = 4, /**< handle_id=RenderHandle. */
    SKOLLA_CMD_HAPTIC           = 5, /**< handle_id=device_instance_id, secondary_id=(slot<<16)|amp_u16, payload=duration_ms. */
    /**
     * Upload an engine-generated UI texture (e.g. the font atlas):
     * handle_id=texture_id, secondary_id=(width<<16)|height, payload=byte offset
     * in string_arena of width*height*4 bytes (RGBA8, premultiplied alpha,
     * rows top to bottom). Delivered no later than the first frame drawing it.
     */
    SKOLLA_CMD_CREATE_TEXTURE   = 6,
    SKOLLA_CMD_RELEASE_TEXTURE  = 7, /**< handle_id=texture_id from CREATE_TEXTURE. */
    /** UI viewport changed: handle_id=width, secondary_id=height, payload=dp ratio*1000. */
    SKOLLA_CMD_UI_VIEWPORT      = 8,
    SKOLLA_CMD_UI_STATE         = 9,  /**< UI focus/hover changed: handle_id=SkollaUIStateFlags. */
    /**
     * Play an audio asset registered via REGISTER_ASSET:
     * handle_id=voice_id (0=one-shot, >0=addressable), secondary_id=asset_id,
     * payload=((bus&0xF)<<28)|((play_flags&0xF)<<24)|((pitch_pct&0xFF)<<16)|(vol_u16&0xFFFF),
     * where pitch_pct=100 is 1.0x pitch and vol_u16=65535 is 1.0 volume.
     */
    SKOLLA_CMD_AUDIO_PLAY       = 10,
    /**
     * Control a playing voice or bus: handle_id=voice_id or SkollaAudioBus,
     * secondary_id=SkollaAudioControlAction, payload=value*1000 (for volume/pitch).
     */
    SKOLLA_CMD_AUDIO_CONTROL    = 11,
    /**
     * Set audio bus gain and mute state: handle_id=SkollaAudioBus,
     * secondary_id=muted (0 or 1), payload=volume*1000 (0..2000; 1000=1.0).
     */
    SKOLLA_CMD_AUDIO_BUS_VOLUME = 12,
    /** Host application lifecycle request: handle_id=SkollaHostAction (QUIT / RELOAD). */
    SKOLLA_CMD_HOST_ACTION      = 13
} SkollaCommandType;

/** @brief Logical audio mixing bus (SKOLLA_CMD_AUDIO_PLAY / AUDIO_BUS_VOLUME). */
typedef enum SkollaAudioBus {
    SKOLLA_AUDIO_BUS_MASTER = 0,
    SKOLLA_AUDIO_BUS_MUSIC  = 1,
    SKOLLA_AUDIO_BUS_SFX    = 2,
    SKOLLA_AUDIO_BUS_UI     = 3
} SkollaAudioBus;

/** @brief Bitmask flags for SKOLLA_CMD_AUDIO_PLAY. */
typedef enum SkollaAudioPlayFlags {
    SKOLLA_AUDIO_PLAY_NONE    = 0u,
    SKOLLA_AUDIO_PLAY_LOOP    = 1u << 0,
    SKOLLA_AUDIO_PLAY_SPATIAL = 1u << 1
} SkollaAudioPlayFlags;

/** @brief Control actions for SKOLLA_CMD_AUDIO_CONTROL. */
typedef enum SkollaAudioControlAction {
    SKOLLA_AUDIO_STOP       = 0,
    SKOLLA_AUDIO_PAUSE      = 1,
    SKOLLA_AUDIO_RESUME     = 2,
    SKOLLA_AUDIO_SET_VOLUME = 3,
    SKOLLA_AUDIO_SET_PITCH  = 4,
    SKOLLA_AUDIO_STOP_BUS   = 5,
    SKOLLA_AUDIO_PAUSE_BUS  = 6,
    SKOLLA_AUDIO_RESUME_BUS = 7
} SkollaAudioControlAction;

/** @brief Application-level host actions for SKOLLA_CMD_HOST_ACTION. */
typedef enum SkollaHostAction {
    SKOLLA_HOST_ACTION_QUIT   = 1, /**< Exit the host application (or stop Play mode in editor). */
    SKOLLA_HOST_ACTION_RELOAD = 2  /**< Destroy and recreate the engine instance from project_root. */
} SkollaHostAction;

/**
 * @brief What the UI is doing right now (SKOLLA_CMD_UI_STATE; all clear until the
 *        first such command). For host-side logic such as camera controls or a
 *        soft keyboard; per-event detail is in SkollaInputEvent::ui_flags.
 */
typedef enum SkollaUIStateFlags {
    SKOLLA_UI_POINTER_OVER = 1u << 0, /**< Cursor or a UI touch is on visible/interactive UI. */
    SKOLLA_UI_TEXT_FOCUS   = 1u << 1, /**< A text field has keyboard focus. */
    SKOLLA_UI_NAV_FOCUS    = 1u << 2  /**< A menu has focus: the gamepad drives the UI. */
} SkollaUIStateFlags;

/**
 * @brief Haptic motor slot packed into the high 16 bits of SkollaCommand::secondary_id.
 */
typedef enum SkollaHapticSlot {
    SKOLLA_HAPTIC_LOW_FREQ  = 0, /**< Low-frequency / left rumble motor. */
    SKOLLA_HAPTIC_HIGH_FREQ = 1, /**< High-frequency / right rumble motor. */
    SKOLLA_HAPTIC_BOTH      = 2  /**< Both motors / single-actuator VR controller. */
} SkollaHapticSlot;

/**
 * @brief Cold path: one lifecycle/asset/haptic command (16 bytes).
 *
 * Variable-size data lives in `string_arena`, referenced by byte offset in
 * `payload`: UTF-8 NUL-terminated asset URIs (REGISTER_ASSET) and raw texture
 * pixels (CREATE_TEXTURE). Haptic commands pack parameters
 * directly into `secondary_id` and `payload` (never into `string_arena`,
 * avoiding unaligned binary reads).
 */
typedef struct SkollaCommand {
    uint32_t type;             /**< SkollaCommandType value. */
    uint32_t handle_id;        /**< RenderHandle, AssetID, or device_instance_id (HAPTIC). */
    uint32_t secondary_id;     /**< AssetID (INSTANTIATE), or (SkollaHapticSlot<<16)|amplitude_u16 (HAPTIC). */
    uint32_t payload;          /**< string_arena offset (REGISTER_ASSET, CREATE_TEXTURE), or see SkollaCommandType. */
} SkollaCommand;

/**
 * @brief The single per-frame snapshot returned once per frame.
 *
 * All pointers are grouped before scalars so there is zero implicit padding
 * on both 32-bit and 64-bit platforms. Every pointer is owned by the
 * Skolla and remains valid until the host's NEXT call to
 * skolla_engine_swap_and_poll() or skolla_engine_destroy(). Hosts must check
 * count fields before dereferencing pointers (zero counts may carry NULL).
 */
typedef struct SkollaFrameSnapshot {
    const SkollaRenderTransform* transforms;        /**< Dense visible transforms, grouped by batch. */
    const SkollaRenderBatch*     batches;           /**< Contiguous slices of `transforms` per asset. */
    const SkollaBoneMatrix*      bone_matrices;     /**< Flattened bone matrices (animation path). */
    const SkollaUIVertex*        ui_vertices;       /**< UI overlay vertex buffer. */
    const uint32_t*            ui_indices;        /**< UI overlay index buffer. */
    const SkollaUIDrawCommand*   ui_commands;       /**< UI overlay draw batches, in draw order. */
    const SkollaCommand*         commands;          /**< Durable lifecycle/asset/audio/haptic commands. */
    const char*                string_arena;      /**< Command data: UTF-8 strings and texture pixels. */

    SkollaCameraState            camera;            /**< Engine-driven active camera (RH Y-up, 48 B). */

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
} SkollaFrameSnapshot;

/* ---------------------------------------------------------------------------
 * ABI regression guards: pinned sizes & alignments.
 * ------------------------------------------------------------------------ */
SKOLLA_STATIC_ASSERT(sizeof(SkollaEngineConfig) == 3 * sizeof(void*) + 16,
    "SkollaEngineConfig must have zero implicit padding");
SKOLLA_STATIC_ASSERT(sizeof(SkollaRenderTransform) == 64,
    "SkollaRenderTransform must stay 64 bytes (1 cache line)");
SKOLLA_STATIC_ASSERT(SKOLLA_ALIGNOF(SkollaRenderTransform) == 16,
    "SkollaRenderTransform must stay 16-byte aligned (SIMD / Burst)");
SKOLLA_STATIC_ASSERT(sizeof(SkollaCameraState) == 48,
    "SkollaCameraState must stay 48 bytes");
SKOLLA_STATIC_ASSERT(SKOLLA_ALIGNOF(SkollaFrameSnapshot) <= 8,
    "SkollaFrameSnapshot alignment must stay <= 8 for C#/.NET heap safety");
SKOLLA_STATIC_ASSERT(sizeof(SkollaRenderBatch) == 16,
    "SkollaRenderBatch must stay 16 bytes");
SKOLLA_STATIC_ASSERT(SKOLLA_ALIGNOF(SkollaRenderBatch) == 16,
    "SkollaRenderBatch must stay 16-byte aligned");
SKOLLA_STATIC_ASSERT(sizeof(SkollaBoneMatrix) == 64,
    "SkollaBoneMatrix must stay 64 bytes (one flat column-major mat4)");
SKOLLA_STATIC_ASSERT(SKOLLA_ALIGNOF(SkollaBoneMatrix) == 16,
    "SkollaBoneMatrix must stay 16-byte aligned (SIMD / Burst)");
SKOLLA_STATIC_ASSERT(sizeof(SkollaUIVertex) == 20,
    "SkollaUIVertex must stay 20 bytes (5 packed 32-bit words)");
SKOLLA_STATIC_ASSERT(sizeof(SkollaUIDrawCommand) == 28,
    "SkollaUIDrawCommand must stay 28 bytes (7 packed 32-bit words)");
SKOLLA_STATIC_ASSERT(sizeof(SkollaCommand) == 16,
    "SkollaCommand must stay 16 bytes (4 packed 32-bit words)");
SKOLLA_STATIC_ASSERT(sizeof(SkollaFrameSnapshot) == 8 * sizeof(void*) + 96,
    "SkollaFrameSnapshot must have zero implicit padding");

/**
 * @brief Creates a Skolla instance.
 *
 * @param config  Non-NULL configuration struct with `abi_version == SKOLLA_ENGINE_ABI_VERSION`
 *                and `struct_size == sizeof(SkollaEngineConfig)`.
 * @return Opaque engine handle, or NULL on ABI mismatch / allocation failure.
 *         Caller owns the handle and must release it with skolla_engine_destroy().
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
SKOLLA_API void* skolla_engine_create(const SkollaEngineConfig* config) SKOLLA_NOEXCEPT;

/**
 * @brief Destroys a Skolla instance and frees all snapshot memory.
 *
 * Safe to call with a NULL handle (no-op). All previously returned snapshot
 * pointers become invalid immediately.
 *
 * @note Thread-safety: any thread; must not race with other calls on the same
 *       engine. Calls on other engines may run concurrently.
 */
SKOLLA_API void skolla_engine_destroy(void* engine) SKOLLA_NOEXCEPT;

/**
 * @brief Forwards a contiguous batch of raw SkollaInputEvent records.
 *
 * @param engine        Handle from skolla_engine_create().
 * @param input_events  Pointer to contiguous SkollaInputEvent array (may be NULL if count == 0).
 * @param count         Number of events in the array (0 is a valid no-op).
 * @param event_stride  Must equal sizeof(SkollaInputEvent) (32); guards against ABI drift.
 * @return SKOLLA_OK on full stage, SKOLLA_ERR_QUEUE_FULL if any event was dropped,
 *         SKOLLA_ERR_ABI_MISMATCH on stride mismatch, or SKOLLA_ERR_INVALID_ARGUMENT.
 *
 * @note Thread-safety: lock-free, any single producer thread, concurrent with
 *       skolla_engine_step() and skolla_engine_swap_and_poll().
 * @note Memory ownership: caller owns `input_events`; copied before return.
 */
SKOLLA_API SkollaResult skolla_engine_push_input(void* engine, const void* input_events,
                                           uint32_t count, uint32_t event_stride) SKOLLA_NOEXCEPT;

/**
 * @brief Forwards a contiguous batch of 6DOF SkollaPoseEvent records (VR/XR/trackers).
 *
 * Poses fed here drive gameplay, physics/IK, and spatial audio inside the
 * simulation. Render-camera late-latching and XR reprojection remain host-side.
 *
 * @param engine       Handle from skolla_engine_create().
 * @param pose_events  Pointer to contiguous SkollaPoseEvent array (may be NULL if count == 0).
 * @param count        Number of pose events in the array (0 is a valid no-op).
 * @param event_stride Must equal sizeof(SkollaPoseEvent) (48); guards against ABI drift.
 * @return SKOLLA_OK on full stage, SKOLLA_ERR_QUEUE_FULL if any pose was dropped,
 *         SKOLLA_ERR_ABI_MISMATCH on stride mismatch, or SKOLLA_ERR_INVALID_ARGUMENT.
 *
 * @note Thread-safety: lock-free, any single producer thread, concurrent with
 *       skolla_engine_step() and skolla_engine_swap_and_poll().
 * @note Memory ownership: caller owns `pose_events`; copied before return.
 */
SKOLLA_API SkollaResult skolla_engine_push_poses(void* engine, const void* pose_events,
                                           uint32_t count, uint32_t event_stride) SKOLLA_NOEXCEPT;

/**
 * @brief Advances the headless simulation by one tick and commits the state
 *        snapshot to the lock-free triple-buffer mailbox.
 *
 * @param engine      Handle from skolla_engine_create().
 * @param delta_time  Finite, non-negative frame delta in seconds (clamped internally
 *                    to avoid simulation blow-ups; NaN/Inf/negative returns
 *                    SKOLLA_ERR_INVALID_ARGUMENT).
 * @return SKOLLA_OK on success, or an explicit SkollaResult error code.
 *
 * @note Thread-safety: simulation thread only; safe concurrently with
 *       skolla_engine_push_input(), skolla_engine_push_poses(), and
 *       skolla_engine_swap_and_poll().
 */
SKOLLA_API SkollaResult skolla_engine_step(void* engine, float delta_time) SKOLLA_NOEXCEPT;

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
 * @param engine        Handle from skolla_engine_create().
 * @param out_snapshot  Non-NULL destination for the snapshot view.
 * @return SKOLLA_OK on success, or an explicit SkollaResult error code. On
 *         SKOLLA_ERR_OUT_OF_MEMORY, `out_snapshot` holds the current state with
 *         no commands; they stay queued for a later poll.
 *
 * @note Thread-safety: host frame-boundary / render thread only; safe
 *       concurrently with skolla_engine_step(), push_input(), and push_poses().
 * @note Memory ownership: engine owns all buffers referenced by `out_snapshot`;
 *       valid until the host's next call to this function or destroy().
 */
SKOLLA_API SkollaResult skolla_engine_swap_and_poll(void* engine,
                                              SkollaFrameSnapshot* out_snapshot) SKOLLA_NOEXCEPT;

#ifdef __cplusplus
}
#endif

#endif /* SKOLLA_ENGINE_C_API_H */
