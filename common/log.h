/*
 * Simple logging shared by the server and the client.
 *
 *   log_line()  - one event line with a timestamp, e.g.
 *                 "2026-12-02 21:54:01  [SMTP 10.0.0.5:51234] Client connected"
 *   log_error() - the same, marked "ERROR" so problems stand out.
 *
 * Two switches decide what is printed:
 *   g_log_enabled - events (the server always prints them; the client only with --trace)
 *   g_trace       - every protocol line (C: client, S: server), with --trace
 */
#ifndef LOG_H
#define LOG_H

extern int g_log_enabled;
extern int g_trace;

void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void log_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
