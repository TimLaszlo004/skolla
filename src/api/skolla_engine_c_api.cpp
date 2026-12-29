/**
 * @file skolla_engine_c_api.cpp
 * @brief Implementation of the public C-ABI boundary
 *        (include/skolla_engine/skolla_engine_c_api.h).
 *
 * Boundary discipline:
 *  - Every entry point is exported via SKOLLA_API and marked noexcept.
 *  - All C++ exceptions are caught and converted into explicit SkollaResult
 *    codes (or NULL on create) with contextual logging.
 *  - ABI version, struct sizes, and event strides are verified at runtime to
 *    fail fast on host/library version drift.
 */

#include "skolla_engine/skolla_engine_c_api.h"
#include "skolla_engine/skolla_input_event.h"
#include "skolla_engine/skolla_pose_event.h"

#include <cstddef>
#include <new>

#include "core/engine.h"
#include "core/log.h"

using skolla::SkollaEngine;

SKOLLA_API void* skolla_engine_create(const SkollaEngineConfig* config) noexcept {
    if (config == nullptr) {
        SKOLLA_LOG_ERROR("skolla_engine_create: null config pointer");
        return nullptr;
    }

    // Only read log_callback/log_user_data if struct_size is at least large
    // enough to contain them (guards against truncated host structs while
    // ensuring ABI-version mismatch errors still reach the host log callback).
    SkollaLogCallback cb = nullptr;
    void* cb_ud = nullptr;
    if (config->struct_size >= static_cast<uint32_t>(sizeof(SkollaEngineConfig))) {
        cb = config->log_callback;
        cb_ud = config->log_user_data;
    }

    if (config->abi_version != SKOLLA_ENGINE_ABI_VERSION) {
        skolla::log::emit_to(cb, cb_ud, SKOLLA_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "skolla_engine_create: ABI version mismatch (host=%u, library=%u)",
                           config->abi_version, SKOLLA_ENGINE_ABI_VERSION);
        return nullptr;
    }
    if (config->struct_size != static_cast<uint32_t>(sizeof(SkollaEngineConfig))) {
        skolla::log::emit_to(cb, cb_ud, SKOLLA_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "skolla_engine_create: SkollaEngineConfig size mismatch (host=%u, library=%zu)",
                           config->struct_size, sizeof(SkollaEngineConfig));
        return nullptr;
    }
    constexpr uint32_t kValidConfigFlags = static_cast<uint32_t>(SKOLLA_CONFIG_ASYNC_SIM_THREAD);
    if ((config->flags & ~kValidConfigFlags) != 0u) {
        skolla::log::emit_to(cb, cb_ud, SKOLLA_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "skolla_engine_create: unsupported SkollaEngineConfig::flags=0x%x",
                           config->flags);
        return nullptr;
    }
    if (SKOLLA_HAS_THREADS == 0 &&
        (config->flags & static_cast<uint32_t>(SKOLLA_CONFIG_ASYNC_SIM_THREAD)) != 0u) {
        skolla::log::emit_to(cb, cb_ud, SKOLLA_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "skolla_engine_create: SKOLLA_CONFIG_ASYNC_SIM_THREAD needs threads, "
                           "which this platform does not have");
        return nullptr;
    }
    try {
        return new SkollaEngine(*config);
    } catch (const std::bad_alloc&) {
        skolla::log::emit_to(cb, cb_ud, SKOLLA_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "skolla_engine_create: out of memory");
        return nullptr;
    } catch (const std::exception& e) {
        skolla::log::emit_to(cb, cb_ud, SKOLLA_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "skolla_engine_create: unexpected failure: %s", e.what());
        return nullptr;
    } catch (...) {
        skolla::log::emit_to(cb, cb_ud, SKOLLA_LOG_LEVEL_ERROR, __FILE__, __LINE__,
                           "skolla_engine_create: unknown failure");
        return nullptr;
    }
}

SKOLLA_API void skolla_engine_destroy(void* engine) noexcept {
    if (engine == nullptr) {
        return;
    }
    try {
        delete static_cast<SkollaEngine*>(engine);
    } catch (...) {
        SKOLLA_LOG_ERROR("skolla_engine_destroy: exception during teardown");
    }
}

SKOLLA_API SkollaResult skolla_engine_push_input(void* engine, const void* input_events,
                                           uint32_t count, uint32_t event_stride) noexcept {
    if (engine == nullptr) {
        SKOLLA_LOG_WARN("skolla_engine_push_input: null engine handle; %u events ignored", count);
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    const skolla::log::SinkContext log_context(static_cast<SkollaEngine*>(engine)->log_sink());
    if (event_stride != static_cast<uint32_t>(sizeof(SkollaInputEvent))) {
        SKOLLA_LOG_ERROR("skolla_engine_push_input: stride mismatch (host=%u, expected=%zu)",
                       event_stride, sizeof(SkollaInputEvent));
        return SKOLLA_ERR_ABI_MISMATCH;
    }
    if (count == 0u) {
        return SKOLLA_OK;
    }
    if (input_events == nullptr) {
        SKOLLA_LOG_WARN("skolla_engine_push_input: null buffer with count=%u ignored", count);
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    try {
        auto* impl = static_cast<SkollaEngine*>(engine);
        const auto* events = static_cast<const SkollaInputEvent*>(input_events);
        return impl->push_input(events, count);
    } catch (...) {
        SKOLLA_LOG_ERROR("skolla_engine_push_input: unexpected failure");
        return SKOLLA_ERR_INTERNAL;
    }
}

SKOLLA_API SkollaResult skolla_engine_push_poses(void* engine, const void* pose_events,
                                           uint32_t count, uint32_t event_stride) noexcept {
    if (engine == nullptr) {
        SKOLLA_LOG_WARN("skolla_engine_push_poses: null engine handle; %u poses ignored", count);
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    const skolla::log::SinkContext log_context(static_cast<SkollaEngine*>(engine)->log_sink());
    if (event_stride != static_cast<uint32_t>(sizeof(SkollaPoseEvent))) {
        SKOLLA_LOG_ERROR("skolla_engine_push_poses: stride mismatch (host=%u, expected=%zu)",
                       event_stride, sizeof(SkollaPoseEvent));
        return SKOLLA_ERR_ABI_MISMATCH;
    }
    if (count == 0u) {
        return SKOLLA_OK;
    }
    if (pose_events == nullptr) {
        SKOLLA_LOG_WARN("skolla_engine_push_poses: null buffer with count=%u ignored", count);
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    try {
        auto* impl = static_cast<SkollaEngine*>(engine);
        const auto* poses = static_cast<const SkollaPoseEvent*>(pose_events);
        return impl->push_poses(poses, count);
    } catch (...) {
        SKOLLA_LOG_ERROR("skolla_engine_push_poses: unexpected failure");
        return SKOLLA_ERR_INTERNAL;
    }
}

SKOLLA_API SkollaResult skolla_engine_step(void* engine, float delta_time) noexcept {
    if (engine == nullptr) {
        SKOLLA_LOG_WARN("skolla_engine_step: null engine handle ignored");
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    const skolla::log::SinkContext log_context(static_cast<SkollaEngine*>(engine)->log_sink());
    try {
        return static_cast<SkollaEngine*>(engine)->step(delta_time);
    } catch (const std::bad_alloc&) {
        SKOLLA_LOG_ERROR("skolla_engine_step: out of memory");
        return SKOLLA_ERR_OUT_OF_MEMORY;
    } catch (const std::exception& e) {
        SKOLLA_LOG_ERROR("skolla_engine_step: unexpected failure: %s", e.what());
        return SKOLLA_ERR_INTERNAL;
    } catch (...) {
        SKOLLA_LOG_ERROR("skolla_engine_step: unknown failure");
        return SKOLLA_ERR_INTERNAL;
    }
}

SKOLLA_API SkollaResult skolla_engine_swap_and_poll(void* engine,
                                              SkollaFrameSnapshot* out_snapshot) noexcept {
    if (engine == nullptr) {
        SKOLLA_LOG_WARN("skolla_engine_swap_and_poll: null engine handle ignored");
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    const skolla::log::SinkContext log_context(static_cast<SkollaEngine*>(engine)->log_sink());
    if (out_snapshot == nullptr) {
        SKOLLA_LOG_WARN("skolla_engine_swap_and_poll: null out_snapshot ignored");
        return SKOLLA_ERR_INVALID_ARGUMENT;
    }
    try {
        return static_cast<SkollaEngine*>(engine)->swap_and_poll(out_snapshot);
    } catch (const std::bad_alloc&) {
        SKOLLA_LOG_ERROR("skolla_engine_swap_and_poll: out of memory");
        return SKOLLA_ERR_OUT_OF_MEMORY;
    } catch (const std::exception& e) {
        SKOLLA_LOG_ERROR("skolla_engine_swap_and_poll: unexpected failure: %s", e.what());
        return SKOLLA_ERR_INTERNAL;
    } catch (...) {
        SKOLLA_LOG_ERROR("skolla_engine_swap_and_poll: unknown failure");
        return SKOLLA_ERR_INTERNAL;
    }
}
