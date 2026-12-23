/**
 * @file log.h
 * @brief Process-global, reference-counted thread-safe diagnostic logger with
 *        host callback routing (plan rule 6.4: no silent failures).
 *
 * Multiple engine instances may register the same or different callbacks; each
 * (callback, user_data) pair is reference-counted so destroying one instance
 * never tears down logging for a sibling instance sharing the same sink.
 */

#ifndef META_ENGINE_CORE_LOG_H
#define META_ENGINE_CORE_LOG_H

#include "meta_engine/meta_engine_c_api.h"

namespace meta::log {

/** @brief Registers (or increments refcount of) a host log sink. Thread-safe. */
void register_sink(MetaLogCallback callback, void* user_data) noexcept;

/** @brief Decrements refcount and removes a host log sink when it reaches 0. */
void unregister_sink(MetaLogCallback callback, void* user_data) noexcept;

/** @brief Emits a formatted diagnostic message to the active sink (or stderr). */
void emit(MetaLogLevel level, const char* file, int line, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 4, 5)))
#endif
    ;

/**
 * @brief Emits a formatted diagnostic message directly to an explicit callback
 *        (falling back to the active sink / stderr if `callback == nullptr`).
 *        Used for meta_engine_create() errors before engine construction.
 */
void emit_to(MetaLogCallback callback, void* user_data, MetaLogLevel level,
             const char* file, int line, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 6, 7)))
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
