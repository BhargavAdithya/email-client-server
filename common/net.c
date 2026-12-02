/*
 * TCP sockets and line-based connections.
 *
 * Server side:  socket() -> setsockopt(SO_REUSEADDR) -> bind() -> listen() -> accept()
 * Client side:  getaddrinfo() -> socket() -> connect()
 * Both sides:   send() / recv() until one side closes (close()).
 */
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <unistd.h>
#include <stdarg.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define MAX_LINE (1024 * 1024) /* no protocol line here comes close; longer = malformed */

volatile sig_atomic_t g_stop_requested = 0;

int tcp_listen(int port) {
    struct sockaddr_in a;
    int one = 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        log_error("socket() failed: %s", strerror(errno));
        return -1;
    }
    /* SO_REUSEADDR: a restarted server can bind the port again at once, even
     * while old connections are still in the TCP TIME_WAIT state. */
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY); /* 0.0.0.0 = every network interface, not just 127.0.0.1 */
    a.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        log_error("Cannot listen on port %d: %s%s", port, strerror(errno),
                  errno == EADDRINUSE ? " (is another mail server already running?)" : "");
        close(fd);
        return -1;
    }
    if (listen(fd, 64) < 0) { /* 64 = connections the kernel may queue before accept() */
        log_error("listen() on port %d failed: %s", port, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

int tcp_connect(const char *host, int port, char *why, size_t wn) {
    struct addrinfo hints, *res, *ai;
    char ps[16];
    int fd = -1, rc, saved = 0;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(ps, sizeof ps, "%d", port);
    if ((rc = getaddrinfo(host, ps, &hints, &res)) != 0) {
        snprintf(why, wn, "unknown host: %s", gai_strerror(rc));
        return -1;
    }
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        set_timeouts(fd, 10); /* on Linux this also limits how long connect() waits */
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        saved = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        if (saved == EINPROGRESS || saved == EAGAIN || saved == ETIMEDOUT)
            snprintf(why, wn, "no answer within 10 seconds - wrong address, machine off, or a firewall");
        else if (saved == ECONNREFUSED)
            snprintf(why, wn, "connection refused - the mail server is not running on that machine");
        else
            snprintf(why, wn, "%s", strerror(saved ? saved : EHOSTUNREACH));
    }
    return fd;
}

/* SO_RCVTIMEO / SO_SNDTIMEO: recv() and send() give up after `secs` seconds
 * instead of blocking forever when the other side vanishes. */
void set_timeouts(int fd, int secs) {
    struct timeval tv;
    tv.tv_sec = secs;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

void peer_addr(int fd, char *out, size_t n) {
    struct sockaddr_storage ss;
    socklen_t sl = sizeof ss;
    char ip[64] = "unknown";
    int port = 0;
    if (getpeername(fd, (struct sockaddr *)&ss, &sl) == 0) {
        if (ss.ss_family == AF_INET) {
            inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr, ip, sizeof ip);
            port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
        } else if (ss.ss_family == AF_INET6) {
            inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&ss)->sin6_addr, ip, sizeof ip);
            port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
        }
    }
    snprintf(out, n, "%s:%d", ip, port);
}

void conn_init(conn_t *c, int fd, const char *tag, int server_side) {
    c->fd = fd;
    c->len = c->pos = 0;
    c->quiet = 0;
    c->err = CONN_OK;
    snprintf(c->tag, sizeof c->tag, "%s", tag);
    c->in_label = server_side ? "C:" : "S:";
    c->out_label = server_side ? "S:" : "C:";
}

const char *conn_err_text(int err) {
    switch (err) {
    case CONN_CLOSED: return "the other side closed the connection";
    case CONN_TIMEOUT: return "no response - timed out";
    case CONN_STOPPED: return "server shutting down";
    case CONN_TOOLONG: return "line too long (malformed request)";
    case CONN_FAILED: return "network error (connection reset)";
    default: return "ok";
    }
}

/* Trace one protocol line (only with --trace), hiding passwords. */
void conn_log(conn_t *c, int outgoing, const char *text) {
    char buf[256];
    char *p;
    size_t n = strlen(text);
    const char *label = outgoing ? c->out_label : c->in_label;
    if (!g_trace) return;
    if (n > 200) {
        memcpy(buf, text, 200);
        strcpy(buf + 200, " ...");
    } else {
        memcpy(buf, text, n + 1);
    }
    if (label[0] != 'C') {
        /* server replies never contain passwords */
    } else if (!strncasecmp(buf, "PASS ", 5)) {
        strcpy(buf + 5, "********");
    } else if (!strncasecmp(buf, "AUTH PLAIN ", 11)) {
        strcpy(buf + 11, "********");
    } else if ((p = strcasestr(buf, " LOGIN ")) != NULL || (p = strcasestr(buf, " XREGISTER ")) != NULL) {
        p = strchr(p + 1, ' ');           /* space before the username */
        if (p) {
            char *q = strchr(p + 1, ' '); /* space before the password */
            if (q) strcpy(q + 1, "********");
        }
    }
    printf("        [%s] %s %s\n", c->tag, label, buf);
    fflush(stdout);
}

/* Fill the buffer with one recv(). Returns 0, or -1 with c->err set.
 * A signal (EINTR) is retried, so the current operation always completes. */
static int fill(conn_t *c) {
    for (;;) {
        ssize_t r = recv(c->fd, c->buf, sizeof c->buf, 0);
        if (r > 0) {
            c->len = (size_t)r;
            c->pos = 0;
            return 0;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r == 0) c->err = CONN_CLOSED;
        else if (errno == EAGAIN || errno == EWOULDBLOCK) c->err = CONN_TIMEOUT;
        else c->err = CONN_FAILED;
        return -1;
    }
}

int conn_getline(conn_t *c, sbuf *line) {
    sb_clear(line);
    for (;;) {
        char *nl;
        size_t take;
        if (c->pos >= c->len && fill(c) < 0) return -1;
        nl = memchr(c->buf + c->pos, '\n', c->len - c->pos);
        take = nl ? (size_t)(nl - (c->buf + c->pos)) + 1 : c->len - c->pos;
        if (line->len + take > MAX_LINE) {
            c->err = CONN_TOOLONG;
            return -1;
        }
        sb_append(line, c->buf + c->pos, take);
        c->pos += take;
        if (nl) break;
    }
    while (line->len && (line->data[line->len - 1] == '\n' || line->data[line->len - 1] == '\r'))
        line->data[--line->len] = '\0';
    if (!c->quiet) conn_log(c, 0, line->data);
    return (int)line->len;
}

/* Server: wait for the client's next command. Wakes up once a second to see
 * whether a shutdown was requested, and gives up after idle_secs of silence.
 * A shutdown never interrupts a command that is being received or run - it
 * is noticed only here, between two commands. */
int conn_next_command(conn_t *c, sbuf *line, int idle_secs) {
    int waited = 0;
    while (c->pos >= c->len) { /* nothing buffered yet */
        fd_set rf;
        struct timeval tv = {1, 0};
        int r;
        if (g_stop_requested) {
            c->err = CONN_STOPPED;
            return -1;
        }
        FD_ZERO(&rf);
        FD_SET(c->fd, &rf);
        r = select(c->fd + 1, &rf, NULL, NULL, &tv);
        if (r > 0) {
            if (fill(c) < 0) return -1;
            break;
        }
        if (r < 0 && errno != EINTR) {
            c->err = CONN_FAILED;
            return -1;
        }
        if (r == 0 && ++waited >= idle_secs) {
            c->err = CONN_TIMEOUT;
            return -1;
        }
    }
    return conn_getline(c, line);
}

int conn_read_exact(conn_t *c, char *dst, size_t n) {
    while (n) {
        if (c->pos < c->len) {
            size_t k = c->len - c->pos;
            if (k > n) k = n;
            memcpy(dst, c->buf + c->pos, k);
            c->pos += k;
            dst += k;
            n -= k;
            continue;
        }
        if (fill(c) < 0) return -1;
    }
    return 0;
}

/* send() may accept only part of the data (a "partial write"), so keep
 * sending the rest until everything is out. */
int conn_send(conn_t *c, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL); /* no SIGPIPE if the peer is gone */
        if (w < 0) {
            if (errno == EINTR) continue;
            c->err = (errno == EAGAIN || errno == EWOULDBLOCK) ? CONN_TIMEOUT : CONN_FAILED;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

int conn_printf(conn_t *c, const char *fmt, ...) {
    sbuf b;
    va_list ap;
    int rc;
    sb_init(&b);
    va_start(ap, fmt);
    sb_vprintf(&b, fmt, ap);
    va_end(ap);
    rc = conn_send(c, b.data, b.len);
    if (!c->quiet && g_trace) {
        char *s = b.data;
        while (*s) {
            char *e = strstr(s, "\r\n");
            if (e) *e = '\0';
            conn_log(c, 1, s);
            if (!e) break;
            s = e + 2;
        }
    }
    sb_free(&b);
    return rc;
}
