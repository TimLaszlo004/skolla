/**
 * @file log.h
 * @brief Internal thread-safe diagnostic logging with optional host callback
 *        routing (plan rule 6.4: no silent failures).
 *
 * When the host provides a MetaLogCallback in MetaEngineConfig, all engine
 * diagnostics route directly to it (e.g., Unity Debug.LogError); otherwise
 * messages are written to stderr. Formatting uses a fixed stack buffer so
 * logging performs zero heap allocations.
 */

#ifndef META_ENGINE_CORE_LOG_H
#define META_ENGINE_CORE_LOG_H

#include "meta_engine/meta_engine_c_api.h"

namespace meta::log {

/** @brief Installs a host log callback (NULL reverts to stderr). Thread-safe. */
void set_sink(MetaLogCallback callback, void* user_data) noexcept;

/** @brief Clears the active sink ONLY if it matches the given pair. Thread-safe. */
void clear_sink_if_matches(MetaLogCallback callback, void* user_data) noexcept;

/** @brief Formats and emits a diagnostic message. Thread-safe, zero heap allocs. */
void emit(MetaLogLevel level, const char* file, int line, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 4, 5)))
#endif
    ;

} // namespace meta::log

#define META_LOG_INFO(fmt, ...) \
    ::meta::log::emit(META_LOG_LEVEL_INFO, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define META_LOG_WARN(fmt, ...) \
    ::meta::log::emit(META_LOG_LEVEL_WARN, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define META_LOG_ERROR(fmt, ...) \
    ::meta::log::emit(META_LOG_LEVEL_ERROR, __FILE__, __LINE__, fmt, ##__VA_ARGS__)

#endif /* META_ENGINE_CORE_LOG_H */
