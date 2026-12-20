/**
 * @file meta_engine_c_api.cpp
 * @brief Implementation of the public C-ABI boundary
 *        (include/meta_engine/meta_engine_c_api.h).
 *
 * Boundary discipline (plan sections 4 & 6):
 *  - Every entry point is noexcept; exceptions from the C++ core are caught
 *    here and converted into logged errors / null returns. Nothing ever
 *    throws across the C-ABI.
 *  - No per-entity functions exist on this boundary by design; hosts get
 *    whole frames via meta_engine_swap_and_poll().
 *  - Null/invalid arguments are logged, never crashed on, never silent.
 */

#include "core/engine.h"
#include "core/log.h"
#include "meta_engine/meta_engine_c_api.h"

#include <new>
#include <string>

using meta::MetaEngine;

void* meta_engine_create(const char* project_root_path, uint32_t is_compiled_mode) noexcept {
    try {
        // project_root_path may be NULL: the engine logs a warning and runs
        // in API-driven mode (documented on the C-ABI docblock).
        std::string root = (project_root_path != nullptr) ? project_root_path : "";
        return new MetaEngine(std::move(root), is_compiled_mode != 0);
    } catch (const std::bad_alloc&) {
        META_LOG_ERROR("meta_engine_create: out of memory");
        return nullptr;
    } catch (const std::exception& e) {
        META_LOG_ERROR("meta_engine_create: unexpected failure: %s", e.what());
        return nullptr;
    } catch (...) {
        META_LOG_ERROR("meta_engine_create: unknown failure");
        return nullptr;
    }
}

void meta_engine_destroy(void* engine) noexcept {
    if (engine == nullptr) {
        return; // Documented no-op, not an error.
    }
    try {
        delete static_cast<MetaEngine*>(engine);
    } catch (...) {
        // Destructors in this codebase are noexcept-by-construction; guard
        // anyway so the boundary promise ("never throws") is unconditional.
        META_LOG_ERROR("meta_engine_destroy: exception during teardown");
    }
}

void meta_engine_push_input(void* engine, const void* input_events, uint32_t count) noexcept {
    if (engine == nullptr) {
        META_LOG_WARN("meta_engine_push_input: null engine handle; %u events ignored", count);
        return;
    }
    if (input_events == nullptr && count != 0) {
        META_LOG_WARN("meta_engine_push_input: null buffer with count=%u ignored", count);
        return;
    }
    try {
        // The buffer is a contiguous array of MetaInputEvent as published in
        // meta_input_event.h; the core C-ABI keeps it void* so these five
        // entry-point symbols never need to change as the event format
        // evolves.
        auto* impl = static_cast<MetaEngine*>(engine);
        const auto* events = static_cast<const MetaInputEvent*>(input_events);
        impl->push_input(events, count);
    } catch (...) {
        META_LOG_ERROR("meta_engine_push_input: unexpected failure");
    }
}

void meta_engine_step(void* engine, float delta_time) noexcept {
    if (engine == nullptr) {
        META_LOG_WARN("meta_engine_step: null engine handle ignored");
        return;
    }
    try {
        static_cast<MetaEngine*>(engine)->step(delta_time);
    } catch (const std::exception& e) {
        META_LOG_ERROR("meta_engine_step: unexpected failure: %s", e.what());
    } catch (...) {
        META_LOG_ERROR("meta_engine_step: unknown failure");
    }
}

void meta_engine_swap_and_poll(void* engine, MetaFrameSnapshot* out_snapshot) noexcept {
    if (engine == nullptr) {
        META_LOG_WARN("meta_engine_swap_and_poll: null engine handle ignored");
        return;
    }
    try {
        static_cast<MetaEngine*>(engine)->swap_and_poll(out_snapshot);
    } catch (const std::exception& e) {
        META_LOG_ERROR("meta_engine_swap_and_poll: unexpected failure: %s", e.what());
    } catch (...) {
        META_LOG_ERROR("meta_engine_swap_and_poll: unknown failure");
    }
}
