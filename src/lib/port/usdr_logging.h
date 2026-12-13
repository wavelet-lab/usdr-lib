// Copyright (c) 2023-2024 Wavelet Lab
// SPDX-License-Identifier: MIT

#ifndef USDR_LOGGING_H
#define USDR_LOGGING_H

/**
 * @file usdr_logging.h
 * @brief Library logging.
 *
 * The library logs through one process-wide sink (@c stderr by default, see
 * usdrlog_set_log_op()) with one process-wide level.  A message is emitted
 * when its level is numerically less than or equal to the current level.
 *
 * The initial level is ::USDR_LOG_ERROR; it can be preset with the
 * environment variable @c USDR_LOGLEVEL (a number, see the enum below) or
 * with @c loglevel=N in the connection string.
 *
 * @note The @p subsystem arguments of the level and colour functions are
 *       accepted for future use but currently ignored: all settings are
 *       global.  The settings are plain globals without locking; configure
 *       logging before starting threads.
 */
#include "usdr_port.h"
#include <stdarg.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Log levels, most severe first. */
enum {
    USDR_LOG_ERROR,            /**< 0: operation failed. */
    USDR_LOG_CRITICAL_WARNING, /**< 1: likely misbehaviour. */
    USDR_LOG_WARNING,          /**< 2 */
    USDR_LOG_INFO,             /**< 3: configuration summary. */
    USDR_LOG_NOTE,             /**< 4 */
    USDR_LOG_DEBUG,            /**< 5: per-operation detail; also adds the
                                    function name and line to every message. */
    USDR_LOG_TRACE,            /**< 6: register level traffic. */
};

/**
 * @brief Emit a log message (printf style).  Use the USDR_LOG() macro.
 *
 * @param loglevel   One of the @c USDR_LOG_* levels.
 * @param subsystem  Short tag, the first four characters are printed.
 * @param function   Calling function name.
 * @param file       Source file (currently not printed).
 * @param line       Source line.
 * @param fmt        printf format; a trailing newline is added if missing.
 *
 * @note The whole line (time stamp, level, tag, message and newline) is built
 *       in a fixed buffer of about 8.9 kB.  A longer message is truncated;
 *       the line still ends with a newline and, when colours are enabled,
 *       with the colour reset sequence.
 */
void usdrlog_out(unsigned loglevel,
                 const char* subsystem,
                 const char* function,
                 const char* file,
                 int line,
                 const char* fmt, ...)  __attribute__ ((format (printf, 6, 7)));

/** @brief @c va_list variant of usdrlog_out(). */
void usdrlog_vout(unsigned loglevel,
                  const char* subsystem,
                  const char* function,
                  const char* file,
                  int line,
                  const char* fmt,
                  va_list list)  __attribute__ ((format (printf, 6, 0)));

/**
 * @brief Set the global log level.
 * @param subsystem Ignored (reserved for per-subsystem levels); pass @c NULL.
 * @param loglevel  New level, one of @c USDR_LOG_*.
 */
void usdrlog_setlevel(const char* subsystem,
                      unsigned loglevel);

/**
 * @brief Get the global log level.
 * @param subsystem Ignored (reserved for per-subsystem levels); pass @c NULL.
 */
unsigned usdrlog_getlevel(const char* subsystem);

// TODO
// void usdrlog_setoutfunc();

// Helper macros

/**
 * @brief Log a message with the caller's function name and line.
 * @param system  Subsystem tag (string literal of up to 4 characters).
 * @param level   One of @c USDR_LOG_*.
 * @param ...     printf format and arguments.
 */
#define USDR_LOG(system, level, ...) \
    do { \
        usdrlog_out((level), (system), __FUNCTION__, __FILE__, __LINE__, __VA_ARGS__); \
    } while (0)

/**
 * @brief Log sink callback.
 * @param param     Always 0 (reserved).
 * @param sevirity  Level of the message, one of @c USDR_LOG_*.
 * @param log       Complete formatted line including time stamp, tag and
 *                  newline; with colours enabled the colour reset sequence
 *                  follows the newline.  Only valid during the call.
 * @return Ignored.
 *
 * The callback runs on whichever library thread logs, possibly several at
 * once, and must not call back into the library.
 */
typedef int (*s_log_op_t)(uintptr_t param, unsigned sevirity, const char* log);

/** @brief Disable ANSI colour escapes in log lines (the default). */
void usdrlog_disablecolorize(const char* subsystem);
/** @brief Enable ANSI colour escapes in log lines. */
void usdrlog_enablecolorize(const char* subsystem);
/** @brief Tell whether a message of @p loglevel would currently be emitted.
 *  Use it to skip expensive preparation of debug output. */
bool usdr_check_level(unsigned loglevel, const char* subsystem);
/** @brief Replace the log sink (default: write to @c stderr).  @p op must not
 *  be @c NULL. */
void usdrlog_set_log_op( s_log_op_t op );

#ifdef __cplusplus
}
#endif

#endif
