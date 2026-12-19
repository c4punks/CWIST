/**
 * @file log.c
 * @brief Macro-based logging implementation.
 */

#define _POSIX_C_SOURCE 200809L
#include <cwist/core/log.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <strings.h>
#include <time.h>

cwist_macro_log_level_t g_cwist_log_level = CWIST_LOG_LEVEL_NONE;

/**
 * @brief Set g_cwist_log_level from CWIST_LOG_LEVEL.
 *
 * Accepts none, debug, info, warn or error (case-insensitive). An unset or
 * unrecognized value leaves the current level unchanged. The header declared
 * this function before it had a definition, so a call failed to link.
 */
void cwist_log_init(void) {
    static const struct {
        const char *name;
        cwist_macro_log_level_t level;
    } levels[] = {
        {"none", CWIST_LOG_LEVEL_NONE}, {"debug", CWIST_LOG_LEVEL_DEBUG},
        {"info", CWIST_LOG_LEVEL_INFO}, {"warn", CWIST_LOG_LEVEL_WARN},
        {"error", CWIST_LOG_LEVEL_ERROR},
    };
    const char *value = getenv("CWIST_LOG_LEVEL");
    if (!value) return;
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); i++) {
        if (strcasecmp(value, levels[i].name) == 0) {
            g_cwist_log_level = levels[i].level;
            return;
        }
    }
}

/**
 * @brief Write a single log record to stderr with a timestamp and level tag.
 *
 * Emits one line of the form `[LEVEL] [YYYY-MM-DD HH:MM:SS] <formatted message>`
 * to stderr. Unknown level values print as `???`. Output is not buffered beyond
 * the C runtime's default stderr buffering; no synchronization is performed, so
 * interleaving may occur when called concurrently from multiple threads.
 *
 * @param level Severity tag for the record (INFO, WARN, ERROR, DEBUG, or other).
 * @param fmt   printf-style format string, followed by its arguments.
 */
void cwist_log_write(cwist_macro_log_level_t level, const char *fmt, ...) {
    const char *level_str = "???";
    switch (level) {
        case CWIST_LOG_LEVEL_INFO: level_str = "INFO"; break;
        case CWIST_LOG_LEVEL_WARN: level_str = "WARN"; break;
        case CWIST_LOG_LEVEL_ERROR: level_str = "ERROR"; break;
        case CWIST_LOG_LEVEL_DEBUG: level_str = "DEBUG"; break;
        default: break;
    }

    time_t now = time(NULL);
    struct tm tm_info;
    char time_buf[32];
    if (localtime_r(&now, &tm_info)) {
        if (strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", &tm_info) == 0) {
            snprintf(time_buf, sizeof(time_buf), "unknown");
        }
    } else {
        snprintf(time_buf, sizeof(time_buf), "unknown");
    }

    fprintf(stderr, "[%s] [%s] ", level_str, time_buf);

    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);

    fprintf(stderr, "\n");
}
