/**
 * @file log.h
 * @brief Logging helpers shared by every runtime module.
 */
#ifndef IOSRT_LOG_H
#define IOSRT_LOG_H

#include <stdbool.h>
#include <stdint.h>

typedef enum IosrtLogLevel {
  LOG_TRACE = 0,
  LOG_DEBUG = 1,
  LOG_INFO = 2,
  LOG_WARN = 3,
  LOG_ERROR = 4,
  LOG_NONE = 5,
} IosrtLogLevel;

/** Configure the minimum level (default LOG_INFO) and an optional file sink. */
void log_init(IosrtLogLevel level, const char *file_path);
void log_shutdown(void);
void log_set_level(IosrtLogLevel level);
bool log_enabled(IosrtLogLevel level);

/** printf-style log entry. Adds "[tag] " and a newline. */
void log_printf(IosrtLogLevel level, const char *tag, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

#define LOGI(tag, ...) log_printf(LOG_INFO, tag, __VA_ARGS__)
#define LOGW(tag, ...) log_printf(LOG_WARN, tag, __VA_ARGS__)
#define LOGE(tag, ...) log_printf(LOG_ERROR, tag, __VA_ARGS__)
#define LOGD(tag, ...) log_printf(LOG_DEBUG, tag, __VA_ARGS__)
#define LOGT(tag, ...) log_printf(LOG_TRACE, tag, __VA_ARGS__)

#endif /* IOSRT_LOG_H */
