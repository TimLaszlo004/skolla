/**
 * @file log.h
 * @brief Minimal internal logging macro set (plan rule 6.4: no silent
 *        failures - every error crossing internal paths gets a contextual
 *        message on stderr; the C-ABI layer additionally converts exceptions
 *        to error codes/null returns).
 */

#ifndef META_ENGINE_CORE_LOG_H
#define META_ENGINE_CORE_LOG_H

#include <cstdio>

#define META_LOG(tag, fmt, ...) \
    std::fprintf(stderr, "[meta-engine][%s] %s:%d: " fmt "\n", (tag), __FILE__, __LINE__, ##__VA_ARGS__)

#define META_LOG_ERROR(fmt, ...) META_LOG("error", fmt, ##__VA_ARGS__)
#define META_LOG_WARN(fmt, ...)  META_LOG("warn",  fmt, ##__VA_ARGS__)

#endif /* META_ENGINE_CORE_LOG_H */
