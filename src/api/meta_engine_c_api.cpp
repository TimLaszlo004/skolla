/**
 * @file meta_engine_c_api.cpp
 * @brief Implementation of the public C-ABI boundary
 *        (include/meta_engine/meta_engine_c_api.h).
 *
 * Boundary discipline:
 *  - Every entry point is exported via META_API and marked noexcept.
 *  - All C++ exceptions are caught and converted into explicit MetaResult
 *    codes (or NULL on create) with contextual logging.
 *  - ABI version, struct sizes, and event strides are verified at runtime to
 *    fail fast on host/library version drift.
 */

#include "meta_engine/meta_engine_c_api.h"
#include "meta_engine/meta_input_event.h"
#include "meta_engine/meta_pose_event.h"

#include <cstddef>
#include <new>

#include "core/engine.h"
#include "core/log.h"

using meta::MetaEngine;

META_API void* meta_engine_create(const MetaEngineConfig* config) noexcept {
    if (config == nullptr) {
        META_LOG_ERROR("meta_engine_create: null config pointer");
        return nullptr;
    }

    // Only read log_callback/log_user_data if struct_size is at least large
    // enough to contain them (guards against truncated host structs while
    // ensuring ABI-version mismatch errors still reach the host log callback).
    MetaLogCallback cb = nullptr;
    void* cb_ud = nullptr;
    if (config->struct_size >= static_cast<uint32_t>(sizeof(MetaEngineConfig))) {
        cb = config->log_callback;
        cb_ud = config->log_user_data;
    }

    if (config->abi_version != META_ENGINE_ABI_VERSION) {
        meta::log::emit_to(cb, cb_ud, META_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "meta_engine_create: ABI version mismatch (host=%u, library=%u)",
                           config->abi_version, META_ENGINE_ABI_VERSION);
        return nullptr;
    }
    if (config->struct_size != static_cast<uint32_t>(sizeof(MetaEngineConfig))) {
        meta::log::emit_to(cb, cb_ud, META_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "meta_engine_create: MetaEngineConfig size mismatch (host=%u, library=%zu)",
                           config->struct_size, sizeof(MetaEngineConfig));
        return nullptr;
    }
    constexpr uint32_t kValidConfigFlags = static_cast<uint32_t>(META_CONFIG_ASYNC_SIM_THREAD);
    if ((config->flags & ~kValidConfigFlags) != 0u) {
        meta::log::emit_to(cb, cb_ud, META_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "meta_engine_create: unsupported MetaEngineConfig::flags=0x%x",
                           config->flags);
        return nullptr;
    }
    if (META_HAS_THREADS == 0 &&
        (config->flags & static_cast<uint32_t>(META_CONFIG_ASYNC_SIM_THREAD)) != 0u) {
        meta::log::emit_to(cb, cb_ud, META_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "meta_engine_create: META_CONFIG_ASYNC_SIM_THREAD needs threads, "
                           "which this platform does not have");
        return nullptr;
    }
    try {
        return new MetaEngine(*config);
    } catch (const std::bad_alloc&) {
        meta::log::emit_to(cb, cb_ud, META_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "meta_engine_create: out of memory");
        return nullptr;
    } catch (const std::exception& e) {
        meta::log::emit_to(cb, cb_ud, META_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "meta_engine_create: unexpected failure: %s", e.what());
        return nullptr;
    } catch (...) {
        meta::log::emit_to(cb, cb_ud, META_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "meta_engine_create: unknown failure");
        return nullptr;
    }
}

META_API void meta_engine_destroy(void* engine) noexcept {
    if (engine == nullptr) {
        return;
    }
    try {
        delete static_cast<MetaEngine*>(engine);
    } catch (...) {
        META_LOG_ERROR("meta_engine_destroy: exception during teardown");
    }
}

META_API MetaResult meta_engine_push_input(void* engine, const void* input_events,
                                           uint32_t count, uint32_t event_stride) noexcept {
    if (engine == nullptr) {
        META_LOG_WARN("meta_engine_push_input: null engine handle; %u events ignored", count);
        return META_ERR_INVALID_ARGUMENT;
    }
    const meta::log::SinkContext log_context(static_cast<MetaEngine*>(engine)->log_sink());
    if (event_stride != static_cast<uint32_t>(sizeof(MetaInputEvent))) {
        META_LOG_ERROR("meta_engine_push_input: stride mismatch (host=%u, expected=%zu)",
                       event_stride, sizeof(MetaInputEvent));
        return META_ERR_ABI_MISMATCH;
    }
    if (count == 0u) {
        return META_OK;
    }
    if (input_events == nullptr) {
        META_LOG_WARN("meta_engine_push_input: null buffer with count=%u ignored", count);
        return META_ERR_INVALID_ARGUMENT;
    }
    try {
        auto* impl = static_cast<MetaEngine*>(engine);
        const auto* events = static_cast<const MetaInputEvent*>(input_events);
        return impl->push_input(events, count);
    } catch (...) {
        META_LOG_ERROR("meta_engine_push_input: unexpected failure");
        return META_ERR_INTERNAL;
    }
}

META_API MetaResult meta_engine_push_poses(void* engine, const void* pose_events,
                                           uint32_t count, uint32_t event_stride) noexcept {
    if (engine == nullptr) {
        META_LOG_WARN("meta_engine_push_poses: null engine handle; %u poses ignored", count);
        return META_ERR_INVALID_ARGUMENT;
    }
    const meta::log::SinkContext log_context(static_cast<MetaEngine*>(engine)->log_sink());
    if (event_stride != static_cast<uint32_t>(sizeof(MetaPoseEvent))) {
        META_LOG_ERROR("meta_engine_push_poses: stride mismatch (host=%u, expected=%zu)",
                       event_stride, sizeof(MetaPoseEvent));
        return META_ERR_ABI_MISMATCH;
    }
    if (count == 0u) {
        return META_OK;
    }
    if (pose_events == nullptr) {
        META_LOG_WARN("meta_engine_push_poses: null buffer with count=%u ignored", count);
        return META_ERR_INVALID_ARGUMENT;
    }
    try {
        auto* impl = static_cast<MetaEngine*>(engine);
        const auto* poses = static_cast<const MetaPoseEvent*>(pose_events);
        return impl->push_poses(poses, count);
    } catch (...) {
        META_LOG_ERROR("meta_engine_push_poses: unexpected failure");
        return META_ERR_INTERNAL;
    }
}

META_API MetaResult meta_engine_step(void* engine, float delta_time) noexcept {
    if (engine == nullptr) {
        META_LOG_WARN("meta_engine_step: null engine handle ignored");
        return META_ERR_INVALID_ARGUMENT;
    }
    const meta::log::SinkContext log_context(static_cast<MetaEngine*>(engine)->log_sink());
    try {
        return static_cast<MetaEngine*>(engine)->step(delta_time);
    } catch (const std::bad_alloc&) {
        META_LOG_ERROR("meta_engine_step: out of memory");
        return META_ERR_OUT_OF_MEMORY;
    } catch (const std::exception& e) {
        META_LOG_ERROR("meta_engine_step: unexpected failure: %s", e.what());
        return META_ERR_INTERNAL;
    } catch (...) {
        META_LOG_ERROR("meta_engine_step: unknown failure");
        return META_ERR_INTERNAL;
    }
}

META_API MetaResult meta_engine_swap_and_poll(void* engine,
                                              MetaFrameSnapshot* out_snapshot) noexcept {
    if (engine == nullptr) {
        META_LOG_WARN("meta_engine_swap_and_poll: null engine handle ignored");
        return META_ERR_INVALID_ARGUMENT;
    }
    const meta::log::SinkContext log_context(static_cast<MetaEngine*>(engine)->log_sink());
    if (out_snapshot == nullptr) {
        META_LOG_WARN("meta_engine_swap_and_poll: null out_snapshot ignored");
        return META_ERR_INVALID_ARGUMENT;
    }
    try {
        return static_cast<MetaEngine*>(engine)->swap_and_poll(out_snapshot);
    } catch (const std::bad_alloc&) {
        META_LOG_ERROR("meta_engine_swap_and_poll: out of memory");
        return META_ERR_OUT_OF_MEMORY;
    } catch (const std::exception& e) {
        META_LOG_ERROR("meta_engine_swap_and_poll: unexpected failure: %s", e.what());
        return META_ERR_INTERNAL;
    } catch (...) {
        META_LOG_ERROR("meta_engine_swap_and_poll: unknown failure");
        return META_ERR_INTERNAL;
    }
}
