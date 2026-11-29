/* TCP helpers and a buffered, logged line connection used by every protocol. */
#ifndef NET_H
#define NET_H

#include <stddef.h>
#include "util.h"

typedef struct {
    int fd;
    char buf[16384];
    size_t len, pos;
    char tag[96];          /* e.g. "SMTP 10.0.0.5" - prefix for log lines */
    const char *in_label;  /* "C:" or "S:" for received lines */
    const char *out_label; /* "C:" or "S:" for sent lines */
    int quiet;             /* 1 = do not log (bulk message data) */
} conn_t;

int tcp_listen(int port);
int tcp_connect(const char *host, int port);
void set_timeouts(int fd, int secs);
void peer_addr(int fd, char *out, size_t n);

void conn_init(conn_t *c, int fd, const char *tag, int server_side);
int conn_getline(conn_t *c, sbuf *line);   /* strips CRLF; -1 on EOF/error */
int conn_read_exact(conn_t *c, char *dst, size_t n);
int conn_send(conn_t *c, const void *data, size_t n);
int conn_printf(conn_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void conn_log(conn_t *c, int outgoing, const char *text);

#endif
