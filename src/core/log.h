/**
 * @file log.h
 * @brief Process-global diagnostic logger with host callback routing
 *        (plan rule 6.4: no silent failures).
 *
 * A message logged while a thread runs an engine (SinkContext) goes to that
 * engine's callback; anything else goes to the newest registered callback.
 *
 * Callbacks run WITHOUT the logger mutex held, so they may call back into the
 * engine and may take host locks. A message logged from inside a callback goes
 * to stderr instead of recursing into it. Each (callback, user_data) pair is
 * reference-counted; dropping the last reference waits for calls still running
 * on other threads, after which user_data is safe to free.
 */

#ifndef META_ENGINE_CORE_LOG_H
#define META_ENGINE_CORE_LOG_H

#include <memory>

#include "meta_engine/meta_engine_c_api.h"

namespace meta::log {

struct Sink;

/**
 * @brief Keeps a host log callback registered for this object's lifetime.
 *        RAII so that a throwing owner constructor cannot leak the sink.
 */
class ScopedSink {
public:
    ScopedSink(MetaLogCallback callback, void* user_data) noexcept;
    ~ScopedSink();
    ScopedSink(const ScopedSink&) = delete;
    ScopedSink& operator=(const ScopedSink&) = delete;

private:
    friend class SinkContext;
    std::shared_ptr<Sink> sink_; // null: no callback, or registration failed
};

/**
 * @brief Routes the current thread's messages to one engine's callback (or to
 *        stderr if it has none) for this object's lifetime. Nests.
 */
class SinkContext {
public:
    explicit SinkContext(const ScopedSink& engine_sink) noexcept;
    ~SinkContext();
    SinkContext(const SinkContext&) = delete;
    SinkContext& operator=(const SinkContext&) = delete;

private:
    friend struct SinkRouting;
    std::shared_ptr<Sink> sink_; // own reference: the engine may be destroyed meanwhile
    const SinkContext*    outer_;
};

/**
 * @brief While alive, this thread's errors are logged as warnings. For attempts
 *        that have a fallback, so that "error" keeps meaning something failed.
 */
class ErrorsAsWarnings {
public:
    ErrorsAsWarnings() noexcept;
    ~ErrorsAsWarnings();
    ErrorsAsWarnings(const ErrorsAsWarnings&) = delete;
    ErrorsAsWarnings& operator=(const ErrorsAsWarnings&) = delete;

private:
    bool previous_;
};

/** @brief Emits a formatted diagnostic message to the routed sink (or stderr). */
void emit(MetaLogLevel level, const char* file, int line, const char* fmt, ...) noexcept
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 4, 5)))
#endif
    ;

/**
 * @brief Emits a formatted diagnostic message directly to an explicit callback
 *        (falling back to the newest sink / stderr if `callback == nullptr`).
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
