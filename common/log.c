#include "log.h"

#include <stdio.h>
#include <stdarg.h>
#include <time.h>

int g_log_enabled = 1;
int g_trace = 0;

static void vlog(const char *level, const char *fmt, va_list ap) {
    char ts[32];
    time_t t = time(NULL);
    struct tm tm;
    if (!g_log_enabled) return;
    localtime_r(&t, &tm);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    printf("%s  %s", ts, level);
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout); /* so the log appears at once, even when redirected to a file */
}

void log_line(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog("", fmt, ap);
    va_end(ap);
}

void log_error(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog("ERROR ", fmt, ap);
    va_end(ap);
}
