/**
 * @file log.cpp
 * @brief Thread-safe diagnostic logger with host callback routing.
 */

#include "core/log.h"

#include <algorithm>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <vector>

namespace skolla::log {

struct Sink {
    SkollaLogCallback callback = nullptr;
    void*           user_data = nullptr;
    uint32_t        refcount = 0; // ScopedSinks sharing this pair
    uint32_t        running = 0;  // callback invocations in progress
};

namespace {

std::mutex g_sink_mutex; // guards g_sinks and the Sink counters, never held during a callback
std::condition_variable g_call_finished;
std::vector<std::shared_ptr<Sink>> g_sinks;

// The callbacks the current thread is inside, linked through stack frames.
struct ActiveCall {
    SkollaLogCallback   callback;
    void*             user_data;
    const Sink*       sink; // null for emit_to() with an explicit callback
    const ActiveCall* outer;
};
thread_local const ActiveCall* t_active_call = nullptr;

// Innermost engine this thread is running; null outside any engine.
thread_local const SinkContext* t_context = nullptr;

thread_local bool t_errors_as_warnings = false;

bool inside_callback(SkollaLogCallback callback, void* user_data) noexcept {
    for (const ActiveCall* call = t_active_call; call != nullptr; call = call->outer) {
        if (call->callback == callback && call->user_data == user_data) {
            return true;
        }
    }
    return false;
}

void invoke(SkollaLogCallback callback, void* user_data, const Sink* sink, SkollaLogLevel level,
            const char* message) noexcept {
    const ActiveCall call{callback, user_data, sink, t_active_call};
    t_active_call = &call;
    callback(static_cast<uint32_t>(level), message, user_data);
    t_active_call = call.outer;
}

} // namespace

struct SinkRouting {
    /** @brief The sink for a message logged now. Call with g_sink_mutex held. */
    static std::shared_ptr<Sink> target() noexcept {
        std::shared_ptr<Sink> sink;
        if (t_context != nullptr) {
            sink = t_context->sink_;
        } else if (!g_sinks.empty()) {
            sink = g_sinks.back();
        }
        if (sink && (sink->refcount == 0u || inside_callback(sink->callback, sink->user_data))) {
            sink.reset();
        }
        return sink;
    }
};

namespace {

void dispatch(SkollaLogLevel level, const char* message) noexcept {
    std::shared_ptr<Sink> sink;
    {
        std::lock_guard<std::mutex> lock(g_sink_mutex);
        sink = SinkRouting::target();
        if (sink) {
            ++sink->running;
        }
    }
    if (!sink) {
        std::fprintf(stderr, "%s\n", message);
        return;
    }
    invoke(sink->callback, sink->user_data, sink.get(), level, message);
    {
        std::lock_guard<std::mutex> lock(g_sink_mutex);
        --sink->running;
    }
    g_call_finished.notify_all();
}

const char* level_tag(SkollaLogLevel level) noexcept {
    switch (level) {
    case SKOLLA_LOG_LEVEL_INFO:  return "info";
    case SKOLLA_LOG_LEVEL_WARN:  return "warn";
    case SKOLLA_LOG_LEVEL_ERROR: return "error";
    default:                   return "log";
    }
}

void format_message(char* out, size_t out_size, SkollaLogLevel level, const char* file,
                    int line, const char* fmt, va_list args) noexcept {
    char payload[512];
    std::vsnprintf(payload, sizeof(payload), fmt, args);
    std::snprintf(out, out_size, "[skolla][%s] %s:%d: %s",
                  level_tag(level), file ? file : "?", line, payload);
}

} // namespace

ScopedSink::ScopedSink(SkollaLogCallback callback, void* user_data) noexcept {
    if (callback == nullptr) {
        return;
    }
    try {
        std::lock_guard<std::mutex> lock(g_sink_mutex);
        for (const std::shared_ptr<Sink>& existing : g_sinks) {
            if (existing->callback == callback && existing->user_data == user_data) {
                sink_ = existing;
                ++sink_->refcount;
                return;
            }
        }
        auto created = std::make_shared<Sink>(Sink{callback, user_data, 1u, 0u});
        g_sinks.push_back(created);
        sink_ = std::move(created);
    } catch (...) {
        // Out of memory: stay unregistered and keep logging to stderr.
    }
}

ScopedSink::~ScopedSink() {
    if (!sink_) {
        return;
    }
    std::unique_lock<std::mutex> lock(g_sink_mutex);
    if (--sink_->refcount > 0u) {
        return;
    }
    g_sinks.erase(std::find(g_sinks.begin(), g_sinks.end(), sink_)); // no new calls start

    // Calls on this thread's own stack (engine destroyed inside its callback)
    // cannot finish while we wait, so only wait for the other threads.
    uint32_t own_calls = 0u;
    for (const ActiveCall* call = t_active_call; call != nullptr; call = call->outer) {
        own_calls += (call->sink == sink_.get()) ? 1u : 0u;
    }
    g_call_finished.wait(lock, [&] { return sink_->running == own_calls; });
}

SinkContext::SinkContext(const ScopedSink& engine_sink) noexcept
    : sink_(engine_sink.sink_), outer_(t_context) {
    t_context = this;
}

SinkContext::~SinkContext() {
    t_context = outer_;
}

ErrorsAsWarnings::ErrorsAsWarnings() noexcept : previous_(t_errors_as_warnings) {
    t_errors_as_warnings = true;
}

ErrorsAsWarnings::~ErrorsAsWarnings() {
    t_errors_as_warnings = previous_;
}

void emit(SkollaLogLevel level, const char* file, int line, const char* fmt, ...) noexcept {
    if (t_errors_as_warnings && level == SKOLLA_LOG_LEVEL_ERROR) {
        level = SKOLLA_LOG_LEVEL_WARN;
    }
    char formatted[640];
    va_list args;
    va_start(args, fmt);
    format_message(formatted, sizeof(formatted), level, file, line, fmt, args);
    va_end(args);
    dispatch(level, formatted);
}

void emit_to(SkollaLogCallback callback, void* user_data, SkollaLogLevel level,
             const char* file, int line, const char* fmt, ...) noexcept {
    char formatted[640];
    va_list args;
    va_start(args, fmt);
    format_message(formatted, sizeof(formatted), level, file, line, fmt, args);
    va_end(args);

    if (callback == nullptr) {
        dispatch(level, formatted);
    } else if (inside_callback(callback, user_data)) {
        std::fprintf(stderr, "%s\n", formatted);
    } else {
        invoke(callback, user_data, nullptr, level, formatted);
    }
}

} // namespace skolla::log
