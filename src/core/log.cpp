/**
 * @file log.cpp
 * @brief Thread-safe diagnostic logger with host callback routing.
 */

#include "core/log.h"

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace meta::log {

namespace {

std::mutex g_sink_mutex;
MetaLogCallback g_callback = nullptr;
void* g_user_data = nullptr;

const char* level_tag(MetaLogLevel level) noexcept {
    switch (level) {
    case META_LOG_LEVEL_INFO:  return "info";
    case META_LOG_LEVEL_WARN:  return "warn";
    case META_LOG_LEVEL_ERROR: return "error";
    default:                   return "log";
    }
}

} // namespace

void set_sink(MetaLogCallback callback, void* user_data) noexcept {
    std::lock_guard<std::mutex> lock(g_sink_mutex);
    g_callback = callback;
    g_user_data = user_data;
}

void clear_sink_if_matches(MetaLogCallback callback, void* user_data) noexcept {
    if (callback == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_sink_mutex);
    if (g_callback == callback && g_user_data == user_data) {
        g_callback = nullptr;
        g_user_data = nullptr;
    }
}

void emit(MetaLogLevel level, const char* file, int line, const char* fmt, ...) noexcept {
    char payload[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(payload, sizeof(payload), fmt, args);
    va_end(args);

    char formatted[640];
    std::snprintf(formatted, sizeof(formatted), "[meta-engine][%s] %s:%d: %s",
                  level_tag(level), file ? file : "?", line, payload);

    std::lock_guard<std::mutex> lock(g_sink_mutex);
    if (g_callback != nullptr) {
        g_callback(static_cast<uint32_t>(level), formatted, g_user_data);
    } else {
        std::fprintf(stderr, "%s\n", formatted);
    }
}

} // namespace meta::log
