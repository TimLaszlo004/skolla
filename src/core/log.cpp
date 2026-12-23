/**
 * @file log.cpp
 * @brief Reference-counted, thread-safe diagnostic logger with host callback routing.
 */

#include "core/log.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <vector>

namespace meta::log {

namespace {

struct SinkEntry {
    MetaLogCallback callback = nullptr;
    void*           user_data = nullptr;
    uint32_t        refcount = 0;
};

std::mutex g_sink_mutex;
std::vector<SinkEntry> g_sinks;

const char* level_tag(MetaLogLevel level) noexcept {
    switch (level) {
    case META_LOG_LEVEL_INFO:  return "info";
    case META_LOG_LEVEL_WARN:  return "warn";
    case META_LOG_LEVEL_ERROR: return "error";
    default:                   return "log";
    }
}

void format_message(char* out, size_t out_size, MetaLogLevel level, const char* file,
                    int line, const char* fmt, va_list args) noexcept {
    char payload[512];
    std::vsnprintf(payload, sizeof(payload), fmt, args);
    std::snprintf(out, out_size, "[meta-engine][%s] %s:%d: %s",
                  level_tag(level), file ? file : "?", line, payload);
}

} // namespace

void register_sink(MetaLogCallback callback, void* user_data) noexcept {
    if (callback == nullptr) {
        return;
    }
    try {
        std::lock_guard<std::mutex> lock(g_sink_mutex);
        for (SinkEntry& entry : g_sinks) {
            if (entry.callback == callback && entry.user_data == user_data) {
                ++entry.refcount;
                return;
            }
        }
        g_sinks.push_back(SinkEntry{callback, user_data, 1u});
    } catch (...) {
        // Never throw from logger registration; fall back to stderr.
    }
}

void unregister_sink(MetaLogCallback callback, void* user_data) noexcept {
    if (callback == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_sink_mutex);
    for (auto it = g_sinks.begin(); it != g_sinks.end(); ++it) {
        if (it->callback == callback && it->user_data == user_data) {
            if (it->refcount > 1u) {
                --it->refcount;
            } else {
                g_sinks.erase(it);
            }
            return;
        }
    }
}

void emit(MetaLogLevel level, const char* file, int line, const char* fmt, ...) noexcept {
    char formatted[640];
    va_list args;
    va_start(args, fmt);
    format_message(formatted, sizeof(formatted), level, file, line, fmt, args);
    va_end(args);

    std::lock_guard<std::mutex> lock(g_sink_mutex);
    if (!g_sinks.empty()) {
        const SinkEntry& active = g_sinks.back();
        active.callback(static_cast<uint32_t>(level), formatted, active.user_data);
    } else {
        std::fprintf(stderr, "%s\n", formatted);
    }
}

void emit_to(MetaLogCallback callback, void* user_data, MetaLogLevel level,
             const char* file, int line, const char* fmt, ...) noexcept {
    char formatted[640];
    va_list args;
    va_start(args, fmt);
    format_message(formatted, sizeof(formatted), level, file, line, fmt, args);
    va_end(args);

    std::lock_guard<std::mutex> lock(g_sink_mutex);
    if (callback != nullptr) {
        callback(static_cast<uint32_t>(level), formatted, user_data);
    } else if (!g_sinks.empty()) {
        const SinkEntry& active = g_sinks.back();
        active.callback(static_cast<uint32_t>(level), formatted, active.user_data);
    } else {
        std::fprintf(stderr, "%s\n", formatted);
    }
}

} // namespace meta::log
