/*
 * TCP helpers and a buffered "line connection" used by every protocol.
 *
 * SMTP, POP3 and IMAP are all line-based text protocols: each command and
 * each reply is a line ending in CRLF. TCP itself only delivers a stream of
 * bytes, so one recv() may return half a line or several lines at once.
 * conn_t keeps a buffer and hands out complete lines (conn_getline).
 */
#ifndef NET_H
#define NET_H

#include <stddef.h>
#include <signal.h>
#include "util.h"

/* Why the last read failed (conn_t.err) */
enum {
    CONN_OK = 0,
    CONN_CLOSED,   /* the other side closed the connection             */
    CONN_TIMEOUT,  /* nothing received within the time limit           */
    CONN_FAILED,   /* network error, e.g. connection reset             */
    CONN_STOPPED,  /* the server is shutting down (g_stop_requested)   */
    CONN_TOOLONG   /* a line longer than the protocol allows           */
};

typedef struct {
    int fd;
    char buf[16384];
    size_t len, pos;
    char tag[96];          /* e.g. "SMTP 10.0.0.5:51234" - prefix for log lines */
    const char *in_label;  /* "C:" or "S:" for received lines */
    const char *out_label; /* "C:" or "S:" for sent lines */
    int quiet;             /* 1 = do not trace (bulk message data) */
    int err;               /* CONN_* reason for the last failure */
} conn_t;

/* Set by the server's SIGTERM/SIGINT handler: finish the current command,
 * then close the connection politely. */
extern volatile sig_atomic_t g_stop_requested;

int tcp_listen(int port);
int tcp_connect(const char *host, int port, char *why, size_t wn); /* -1 + reason on failure */
void set_timeouts(int fd, int secs);
void peer_addr(int fd, char *out, size_t n);   /* "10.0.0.5:51234" */

void conn_init(conn_t *c, int fd, const char *tag, int server_side);
int conn_getline(conn_t *c, sbuf *line);   /* strips CRLF; -1 on EOF/error (see c->err) */
int conn_next_command(conn_t *c, sbuf *line, int idle_secs); /* server: wait for the next command */
int conn_read_exact(conn_t *c, char *dst, size_t n);
int conn_send(conn_t *c, const void *data, size_t n);
int conn_printf(conn_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void conn_log(conn_t *c, int outgoing, const char *text);
const char *conn_err_text(int err);

#endif
