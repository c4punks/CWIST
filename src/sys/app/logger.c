/** @file logger.c
 * @brief logger.c interface.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/logger.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include "log_async.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *level_strings[] = {"DEBUG", "INFO", "WARN", "ERROR"};
static const char *level_colors[] = {"\033[36m", "\033[32m", "\033[33m", "\033[31m"};
static const char *color_reset = "\033[0m";

/** @brief Returns the output stream for the given log level.
 * @param level Log level.
 * @return stderr for WARN and ERROR, stdout otherwise.
 */
static FILE *level_file(cwist_log_level_t level) {
    return level >= CWIST_LOG_WARN ? stderr : stdout;
}

/** @brief Creates a logger instance.
 * @param name Logger name copied into the instance; NULL selects "cwist".
 * @return Newly allocated logger on success, NULL on allocation failure.
 * @note Ownership of the returned logger transfers to the caller; release it
 *       with cwist_logger_destroy().
 */
cwist_logger *cwist_logger_create(const char *name) {
    cwist_logger *log = (cwist_logger *)cwist_alloc(sizeof(cwist_logger));
    if (!log) return NULL;
    log->name = cwist_strdup(name ? name : "cwist");
    if (!log->name) {
        cwist_free(log);
        return NULL;
    }
    log->level = CWIST_LOG_INFO;
    /* Colors only when both output streams are terminals; redirected logs
     * (files, pipes, journald) stay free of escape sequences. NO_COLOR
     * (https://no-color.org) turns them off. cwist_logger_set_colors()
     * overrides either way. */
    const char *no_color = getenv("NO_COLOR");
    log->use_colors = !(no_color && no_color[0]) && isatty(STDOUT_FILENO) && isatty(STDERR_FILENO);
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(log->name);
        cwist_gc_scope_disown(log);
    }
    return log;
}

/** @brief Destroys a logger instance and frees its name.
 * @param log Logger to free; NULL is safely ignored.
 */
void cwist_logger_destroy(cwist_logger *log) {
    if (!log) return;
    cwist_free(log->name);
    cwist_free(log);
}

/** @brief Sets the minimum log level that will be emitted.
 * @param log Logger to configure; NULL is safely ignored.
 * @param level New minimum level; messages below it are suppressed.
 */
void cwist_logger_set_level(cwist_logger *log, cwist_log_level_t level) {
    if (log) __atomic_store_n(&log->level, level, __ATOMIC_RELAXED);
}

/** @brief Enables or disables ANSI color output in log lines.
 * @param log Logger to configure; NULL is safely ignored.
 * @param enabled true to colorize level prefixes, false for plain output.
 */
void cwist_logger_set_colors(cwist_logger *log, bool enabled) {
    if (log) __atomic_store_n(&log->use_colors, enabled, __ATOMIC_RELAXED);
}

/** @brief Writes one log line: timestamp, level tag, logger name, message.
 * @param log Logger to log through; NULL is safely ignored.
 * @param level Level of the message; messages below the logger's level are suppressed.
 * @param fmt printf-style format string.
 * @param args Arguments for @p fmt.
 * @note Shared by cwist_logger_log() and the per-level wrappers, so every
 *       entry point formats the message the same way.
 */
static void logger_vlog(cwist_logger *log, cwist_log_level_t level, const char *fmt, va_list args) {
    if (!log || (unsigned)level > CWIST_LOG_ERROR ||
        level < __atomic_load_n(&log->level, __ATOMIC_RELAXED))
        return;
    FILE *out = level_file(level);
    /* localtime_r() takes glibc's timezone lock on every call, which is the
     * most expensive part of a log line once many threads log at once. The
     * stamp only changes once a second, so each thread keeps its last one. */
    static _Thread_local time_t cached_sec = (time_t)-1;
    static _Thread_local char time_buf[32];
    time_t now = time(NULL);
    if (now == (time_t)-1) {
        if (time_buf[0] == '\0') {
            snprintf(time_buf, sizeof(time_buf), "1970-01-01 00:00:00");
        }
    } else if (now != cached_sec) {
        struct tm tm_info;
        struct tm *tm_ptr = localtime_r(&now, &tm_info);
        if (tm_ptr) {
            strftime(time_buf, sizeof(time_buf), "%Y-%m-%d %H:%M:%S", tm_ptr);
        } else {
            snprintf(time_buf, sizeof(time_buf), "1970-01-01 00:00:00");
        }
        cached_sec = now;
    }

    /* Format the whole line first, so it is written with one call (or queued
     * for the async writer) instead of a prefix, a message and a newline. */
    char stack_buf[1024];
    char *line = stack_buf;
    bool use_colors = __atomic_load_n(&log->use_colors, __ATOMIC_RELAXED);
    const char *color = use_colors ? level_colors[level] : "";
    const char *reset = use_colors ? color_reset : "";
    /* With colors off, color and reset are "" and the line reads
     * "[time] [LEVEL] name: ", as before. */
    int prefix = snprintf(NULL, 0, "%s[%s]%s [%s] %s: ", color, time_buf, reset,
                          level_strings[level], log->name);
    va_list measure;
    va_copy(measure, args);
    int body = vsnprintf(NULL, 0, fmt, measure);
    va_end(measure);
    if (prefix < 0 || body < 0) return;
    if ((size_t)prefix > SIZE_MAX - (size_t)body - 2) return;
    size_t len = (size_t)prefix + (size_t)body + 1; /* + newline */
    if (len + 1 > sizeof(stack_buf)) {
        line = cwist_alloc(len + 1);
        if (!line) return;
    }
    snprintf(line, len + 1, "%s[%s]%s [%s] %s: ", color, time_buf, reset, level_strings[level],
             log->name);
    vsnprintf(line + prefix, len + 1 - (size_t)prefix, fmt, args);
    line[len - 1] = '\n';
    line[len] = '\0';

    if (!cwist_log_async_submit(fileno(out), line, len)) {
        /* Sync fallback: no per-line fflush. stdio batches lines in its
         * buffer (block-buffered on pipes and files, line-buffered on a TTY),
         * so delivery is not immediate. Call cwist_log_async_start() for
         * immediate per-line delivery. */
        fwrite(line, 1, len, out);
    }
    if (line != stack_buf) cwist_free(line);
}

/** @brief Logs a formatted message at the given level.
 * @param log Logger to log through; NULL is safely ignored.
 * @param level Level of the message; messages below the logger's level are suppressed.
 * @param fmt printf-style format string.
 * @note The message is written to stdout for levels below WARN and to stderr
 *       otherwise, with a timestamp, level tag, and logger name prefix, followed by a newline.
 *       The shared FILE streams are not locked across the prefix and the message,
 *       so lines from concurrent threads may interleave. In the sync fallback
 *       each line is still one fwrite(3) call (line-at-a-time write
 *       granularity), but stdio block-buffers the bytes, so lines are
 *       delivered in batches rather than per line; a TTY destination stays
 *       line-buffered. Call cwist_log_async_start() for immediate per-line
 *       delivery.
 */
void cwist_logger_log(cwist_logger *log, cwist_log_level_t level, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logger_vlog(log, level, fmt, args);
    va_end(args);
}

/** @brief Logs a formatted message at DEBUG level on stdout.
 * @param log Logger to log through; NULL is safely ignored.
 * @param fmt printf-style format string.
 */
void cwist_logger_debug(cwist_logger *log, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logger_vlog(log, CWIST_LOG_DEBUG, fmt, args);
    va_end(args);
}

/** @brief Logs a formatted message at INFO level on stdout.
 * @param log Logger to log through; NULL is safely ignored.
 * @param fmt printf-style format string.
 */
void cwist_logger_info(cwist_logger *log, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logger_vlog(log, CWIST_LOG_INFO, fmt, args);
    va_end(args);
}

/** @brief Logs a formatted message at WARN level on stderr.
 * @param log Logger to log through; NULL is safely ignored.
 * @param fmt printf-style format string.
 */
void cwist_logger_warn(cwist_logger *log, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logger_vlog(log, CWIST_LOG_WARN, fmt, args);
    va_end(args);
}

/** @brief Logs a formatted message at ERROR level on stderr.
 * @param log Logger to log through; NULL is safely ignored.
 * @param fmt printf-style format string.
 */
void cwist_logger_error(cwist_logger *log, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    logger_vlog(log, CWIST_LOG_ERROR, fmt, args);
    va_end(args);
}
