/**
 * @file wasm_abi.h
 * @brief Guest/Host shared POD linear-memory contract for Phase 3 WASM systems.
 *
 * Strictly ISO C11 and C++20 compatible so gameplay modules authored in C, C++,
 * Rust, Zig, or WAT share identical, zero-padding binary layouts with the C++20
 * Meta-Engine host.
 *
 * Zero-Mistake Zone (plan section 4.4):
 *  - There are NO per-entity WASM host function calls.
 *  - Before each tick, the host gathers matching ECS components in bulk into
 *    contiguous arrays inside WASM linear memory, writes MetaWasmFrameContext,
 *    invokes `wasm_system_update(float dt, uint32_t entity_count)` ONCE, then
 *    scatters ONLY `write_mask` components back into EnTT and drains emitted
 *    MetaWasmCommand records.
 *
 * Required WASM exports:
 *  - `memory` (default linear memory)
 *  - `wasm_system_descriptor() -> uint32_t` (linear-memory offset of MetaWasmSystemDesc)
 *  - `wasm_system_update(float dt, uint32_t entity_count) -> void`
 *
 * Optional WASM exports:
 *  - `wasm_system_bind(uint32_t ctx_ptr) -> void`
 *      Required unless MetaWasmSystemDesc::context_offset != 0. Called once
 *      when the host allocates or grows the linear-memory transfer arena.
 *  - `wasm_system_init() -> void`
 *      Called once at load, BEFORE any wasm_system_bind()/wasm_alloc(), so it
 *      may set up the guest allocator but must not touch the frame context.
 *  - `wasm_system_shutdown() -> void`   (called once before module unload)
 *  - `wasm_alloc(uint32_t size) -> uint32_t` / `wasm_free(uint32_t ptr) -> void`
 *      Optional guest allocator hooks; when omitted the host reserves pages at
 *      the end of linear memory via memory.grow so zero-libc modules work out
 *      of the box. A new block is allocated before the previous one is freed.
 *
 * Data semantics:
 *  - A write_mask record the system leaves bit-identical is not applied.
 *  - Variable-step systems get the events and poses drained by this step.
 *    Fixed-step systems get each event and pose exactly once: everything since
 *    the previous fixed tick (so a tick may get none).
 *
 * Limits and Compiled Mode:
 *  - Every guest call has an instruction budget, including the start function
 *    and static constructors; a system that exceeds it is disabled until
 *    reloaded (WasmSystemConfig::instruction_budget).
 *  - Modules must not import anything.
 *  - AOT modules MUST be built with tools/meta_aotc.py (never plain wamrc): it
 *    enables memory and stack bounds checks, which wamrc omits by default, and
 *    injects the budget check. The engine rejects any other .aot.
 */

#ifndef META_ENGINE_WASM_ABI_H
#define META_ENGINE_WASM_ABI_H

#include <stdint.h>

#include "meta_engine/meta_engine_c_api.h"
#include "meta_engine/meta_input_event.h"
#include "meta_engine/meta_pose_event.h"

#define META_WASM_ABI_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Bitmask of ECS component slices synced to/from WASM linear memory. */
typedef enum MetaWasmComponentBit {
    META_WASM_COMP_NONE            = 0u,
    META_WASM_COMP_LOCAL_TRANSFORM = 1u << 0, /**< MetaWasmTransform (40 B, R/W). */
    META_WASM_COMP_WORLD_TRANSFORM = 1u << 1, /**< MetaWasmTransform (40 B, Read-Only). */
    META_WASM_COMP_RENDERABLE      = 1u << 2, /**< MetaWasmRenderable (8 B, R/W). */
    META_WASM_COMP_PHYSICS_BODY    = 1u << 3, /**< MetaWasmPhysicsBody (32 B, R/W velocities). */
    META_WASM_COMP_SCRIPT_DATA     = 1u << 4, /**< MetaWasmScriptData (64 B, R/W). */

    META_WASM_COMP_ALL_READABLE    = (1u << 5) - 1u,
    META_WASM_COMP_ALL_WRITABLE    = ((1u << 5) - 1u) & ~(1u << 1)
} MetaWasmComponentBit;

/** @brief Feature and scheduling flags declared in MetaWasmSystemDesc::flags. */
typedef enum MetaWasmSystemFlags {
    META_WASM_FLAG_NONE          = 0u,
    META_WASM_FLAG_READ_INPUT    = 1u << 0, /**< Bulk-copy frame MetaInputEvent[] into linear memory. */
    META_WASM_FLAG_READ_POSES    = 1u << 1, /**< Bulk-copy frame MetaPoseEvent[] into linear memory. */
    META_WASM_FLAG_EMIT_COMMANDS = 1u << 2, /**< Provide MetaWasmCommand[] + string arena read-back. */
    META_WASM_FLAG_FIXED_STEP    = 1u << 3, /**< Run inside the 60 Hz fixed physics tick instead of variable step. */

    META_WASM_FLAG_ALL_VALID     = (1u << 4) - 1u
} MetaWasmSystemFlags;

/** @brief Contiguous TRS transform slice element (40 B, matches meta::math::TRS). */
typedef struct MetaWasmTransform {
    float px, py, pz;     /**< Position (RH Y-up meters). */
    float qx, qy, qz, qw; /**< Unit quaternion (Hamilton x, y, z, w). */
    float sx, sy, sz;     /**< Scale. */
} MetaWasmTransform;

/** @brief Contiguous Renderable slice element (8 B, matches meta::Renderable). */
typedef struct MetaWasmRenderable {
    uint32_t asset_id; /**< Host asset id. */
    uint32_t flags;    /**< Bitmask of MetaRenderFlags. */
} MetaWasmRenderable;

/** @brief Contiguous physics body state slice element (32 B). */
typedef struct MetaWasmPhysicsBody {
    float    vx, vy, vz;  /**< Linear velocity (m/s, RH Y-up). */
    float    wx, wy, wz;  /**< Angular velocity (rad/s, RH Y-up). */
    float    mass;        /**< Body mass in kg (read-only on scatter). */
    uint32_t motion_type; /**< 0=Static, 1=Kinematic, 2=Dynamic (read-only on scatter). */
} MetaWasmPhysicsBody;

/** @brief Contiguous 64-byte POD gameplay state element (matches meta::ScriptData). */
typedef struct MetaWasmScriptData {
    uint32_t kind;  /**< Gameplay archetype filter tag (0 = untyped). */
    uint32_t flags; /**< User bitmask. */
    uint32_t u0;    /**< User uint32 slot 0. */
    uint32_t u1;    /**< User uint32 slot 1. */
    float    f[12]; /**< 12 user float slots. */
} MetaWasmScriptData;

/**
 * @brief Self-describing static metadata exported by a WASM gameplay module
 *        via `wasm_system_descriptor() -> uint32_t` (96 bytes).
 */
typedef struct MetaWasmSystemDesc {
    uint32_t abi_version;    /**< Must equal META_WASM_ABI_VERSION. */
    uint32_t struct_size;    /**< Must equal sizeof(MetaWasmSystemDesc) (96). */
    uint32_t read_mask;      /**< Bitmask of MetaWasmComponentBit read by system. */
    uint32_t write_mask;     /**< Bitmask of MetaWasmComponentBit mutated by system. */
    uint32_t flags;          /**< Bitmask of MetaWasmSystemFlags. */
    uint32_t script_kind;    /**< Non-zero filters entities to ScriptData::kind == script_kind. */
    int32_t  priority;       /**< Deterministic tie-breaker (lower runs first). */
    uint32_t context_offset; /**< Optional static MetaWasmFrameContext offset (0 = host-allocated). */
    uint32_t arena_offset;   /**< Optional static transfer arena offset (0 = host-allocated). */
    uint32_t arena_size;     /**< Size in bytes of static transfer arena (if arena_offset != 0). */
    uint32_t max_commands;   /**< Requested command capacity (0 = host default 256). */
    uint32_t reserved0;      /**< Reserved, must be 0. */
    char     name[48];       /**< NUL-terminated UTF-8/ASCII, no whitespace, not starting with '#'. */
} MetaWasmSystemDesc;

/**
 * @brief Per-frame linear-memory header written by the host before calling
 *        `wasm_system_update(dt, entity_count)` (80 bytes, zero padding).
 *
 * All `*_ptr` fields are 32-bit byte offsets inside the module's linear memory
 * (0 when the corresponding slice/channel was not requested or is empty).
 */
typedef struct MetaWasmFrameContext {
    uint32_t entity_count;          /**< Number of entities in every active component slice. */
    uint32_t entity_ids_ptr;        /**< Offset of uint32_t[entity_count] (read-only EnTT IDs). */
    uint32_t local_transforms_ptr;  /**< Offset of MetaWasmTransform[entity_count] or 0. */
    uint32_t world_transforms_ptr;  /**< Offset of MetaWasmTransform[entity_count] or 0 (RO). */
    uint32_t renderables_ptr;       /**< Offset of MetaWasmRenderable[entity_count] or 0. */
    uint32_t physics_bodies_ptr;    /**< Offset of MetaWasmPhysicsBody[entity_count] or 0. */
    uint32_t script_data_ptr;       /**< Offset of MetaWasmScriptData[entity_count] or 0. */
    uint32_t input_events_ptr;      /**< Offset of MetaInputEvent[input_event_count] or 0. */
    uint32_t input_event_count;     /**< Number of staged input events this step. */
    uint32_t pose_events_ptr;       /**< Offset of MetaPoseEvent[pose_event_count] or 0. */
    uint32_t pose_event_count;      /**< Number of staged 6DOF pose events this step. */
    uint32_t commands_ptr;          /**< Offset of MetaWasmCommand[command_capacity] or 0. */
    uint32_t command_capacity;      /**< Max commands the guest may write this step. */
    uint32_t command_count;         /**< IN/OUT: zeroed by host; incremented by guest. */
    uint32_t string_arena_ptr;      /**< Guest-writable UTF-8 scratch buffer for REGISTER_ASSET URIs. */
    uint32_t string_arena_capacity; /**< Capacity in bytes of string_arena_ptr. */
    uint64_t frame_index;           /**< Monotonic simulation step counter. */
    float    delta_time;            /**< Step delta time in seconds. */
    uint32_t reserved0;             /**< Reserved, 0. */
} MetaWasmFrameContext;

/** @brief Deferred structural/physics/host command types emitted by WASM systems. */
typedef enum MetaWasmCommandType {
    META_WASM_CMD_NONE                = 0,
    META_WASM_CMD_SPAWN_ENTITY        = 1,  /**< u0=asset_id, u1=render_flags, u2=script_kind, u3=script_flags, f[0..9]=TRS. */
    META_WASM_CMD_DESTROY_ENTITY      = 2,  /**< entity_id=target entity. */
    META_WASM_CMD_APPLY_IMPULSE       = 3,  /**< entity_id=target, f[0..2]=impulse (kg*m/s). */
    META_WASM_CMD_APPLY_FORCE         = 4,  /**< entity_id=target, f[0..2]=force (N). */
    META_WASM_CMD_SET_LINEAR_VELOCITY = 5,  /**< entity_id=target, f[0..2]=velocity (m/s). */
    META_WASM_CMD_TELEPORT            = 6,  /**< entity_id=target, f[0..9]=world TRS. */
    META_WASM_CMD_EMIT_HAPTIC         = 7,  /**< u0=device_id, u1=MetaHapticSlot, u2=duration_ms, f[0]=amplitude [0,1]. */
    META_WASM_CMD_SET_GRAVITY         = 8,  /**< f[0..2]=gravity (m/s^2). */
    META_WASM_CMD_REGISTER_ASSET      = 9,  /**< u0=asset_id, u1=offset in string_arena, u2=byte length. */
    META_WASM_CMD_UNREGISTER_ASSET    = 10, /**< u0=asset_id. */
    META_WASM_CMD_ATTACH_CHILD        = 11, /**< entity_id=parent, u0=child. */
    META_WASM_CMD_DETACH_CHILD        = 12  /**< entity_id=child. */
} MetaWasmCommandType;

/** @brief One deferred command written by a WASM system into linear memory (64 B). */
typedef struct MetaWasmCommand {
    uint32_t type;      /**< MetaWasmCommandType value. */
    uint32_t entity_id; /**< Target EnTT entity id (from entity_ids_ptr) or 0. */
    uint32_t u0;        /**< Command-specific uint32 payload 0. */
    uint32_t u1;        /**< Command-specific uint32 payload 1. */
    uint32_t u2;        /**< Command-specific uint32 payload 2. */
    uint32_t u3;        /**< Command-specific uint32 payload 3. */
    float    f[10];     /**< Command-specific float payload (e.g. TRS or Vec3). */
} MetaWasmCommand;

/* ---------------------------------------------------------------------------
 * Compile-time ABI layout pins (enforced identically on C11/wasm32 and C++20).
 * ------------------------------------------------------------------------ */
META_STATIC_ASSERT(sizeof(MetaWasmTransform) == 40,
    "MetaWasmTransform must stay 40 bytes (matches meta::math::TRS)");
META_STATIC_ASSERT(sizeof(MetaWasmRenderable) == 8,
    "MetaWasmRenderable must stay 8 bytes (matches meta::Renderable)");
META_STATIC_ASSERT(sizeof(MetaWasmPhysicsBody) == 32,
    "MetaWasmPhysicsBody must stay 32 bytes");
META_STATIC_ASSERT(sizeof(MetaWasmScriptData) == 64,
    "MetaWasmScriptData must stay 64 bytes (matches meta::ScriptData)");
META_STATIC_ASSERT(sizeof(MetaWasmSystemDesc) == 96,
    "MetaWasmSystemDesc must stay 96 bytes");
META_STATIC_ASSERT(sizeof(MetaWasmFrameContext) == 80,
    "MetaWasmFrameContext must stay 80 bytes with zero implicit padding");
META_STATIC_ASSERT(sizeof(MetaWasmCommand) == 64,
    "MetaWasmCommand must stay 64 bytes");

#ifdef __cplusplus
}
#endif

#endif /* META_ENGINE_WASM_ABI_H */
