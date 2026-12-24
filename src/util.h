#ifndef ABGO_UTIL_H
#define ABGO_UTIL_H

#include <stdarg.h>

void log_init(void);
void loader_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void loader_logv(const char *fmt, va_list ap);
void fatal_error(const char *fmt, ...) __attribute__((format(printf, 1, 2), noreturn));
int file_exists(const char *path);

#define L(...) loader_log(__VA_ARGS__)

#endif
