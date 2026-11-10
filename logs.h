#ifndef LOGS_H
#define LOGS_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

/* Log level strings */
#define LOG_LEVEL_INFO   "INFO"
#define LOG_LEVEL_WARN   "WARN"
#define LOG_LEVEL_ERROR  "ERROR"
#define LOG_LEVEL_FATAL  "FATAL"

/* Initialize COM1 serial (delegates to the existing serial driver). */
void logs_init(void);

/* Formatted kernel log with level, source file, and line number.
 * Supports %s, %d, %u, %x, %p, and %%.  Freestanding: no libc. */
void log_write(const char *level, const char *file, int line,
               const char *format, ...) __attribute__((format(printf, 4, 5)));

/* Convenience macros — automatically inject __FILE__ and __LINE__ */
#define LOG_INFO(format, ...)  log_write(LOG_LEVEL_INFO,   __FILE__, __LINE__, format, ##__VA_ARGS__)
#define LOG_WARN(format, ...)  log_write(LOG_LEVEL_WARN,   __FILE__, __LINE__, format, ##__VA_ARGS__)
#define LOG_ERROR(format, ...) log_write(LOG_LEVEL_ERROR,  __FILE__, __LINE__, format, ##__VA_ARGS__)
#define LOG_FATAL(format, ...) log_write(LOG_LEVEL_FATAL,  __FILE__, __LINE__, format, ##__VA_ARGS__)

#endif /* LOGS_H */
