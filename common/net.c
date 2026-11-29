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
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define MAX_LINE (4 * 1024 * 1024)

int tcp_listen(int port) {
    struct sockaddr_in a;
    int one = 1;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
        fprintf(stderr, "Cannot listen on port %d: %s\n", port, strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, 64) < 0) {
        perror("listen");
        close(fd);
        return -1;
    }
    return fd;
}

int tcp_connect(const char *host, int port) {
    struct addrinfo hints, *res, *ai;
    char ps[16];
    int fd = -1;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(ps, sizeof ps, "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0) return -1;
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        set_timeouts(fd, 15); /* also bounds connect() on Linux */
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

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
    snprintf(out, n, "unknown");
    if (getpeername(fd, (struct sockaddr *)&ss, &sl) != 0) return;
    if (ss.ss_family == AF_INET)
        inet_ntop(AF_INET, &((struct sockaddr_in *)&ss)->sin_addr, out, (socklen_t)n);
    else if (ss.ss_family == AF_INET6)
        inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&ss)->sin6_addr, out, (socklen_t)n);
}

void conn_init(conn_t *c, int fd, const char *tag, int server_side) {
    c->fd = fd;
    c->len = c->pos = 0;
    c->quiet = 0;
    snprintf(c->tag, sizeof c->tag, "%s", tag);
    c->in_label = server_side ? "C:" : "S:";
    c->out_label = server_side ? "S:" : "C:";
}

/* Log one protocol line, hiding passwords. */
void conn_log(conn_t *c, int outgoing, const char *text) {
    char buf[256];
    char *p;
    size_t n = strlen(text);
    const char *label = outgoing ? c->out_label : c->in_label;
    int from_client = label[0] == 'C';
    if (n > 200) {
        memcpy(buf, text, 200);
        strcpy(buf + 200, " ...");
    } else {
        memcpy(buf, text, n + 1);
    }
    if (!from_client) {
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
    log_line("[%s] %s %s", c->tag, label, buf);
}

int conn_getline(conn_t *c, sbuf *line) {
    sb_clear(line);
    for (;;) {
        char *nl;
        size_t take;
        if (c->pos >= c->len) {
            ssize_t r = recv(c->fd, c->buf, sizeof c->buf, 0);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return -1;
            c->len = (size_t)r;
            c->pos = 0;
        }
        nl = memchr(c->buf + c->pos, '\n', c->len - c->pos);
        take = nl ? (size_t)(nl - (c->buf + c->pos)) + 1 : c->len - c->pos;
        if (line->len + take > MAX_LINE) return -1;
        sb_append(line, c->buf + c->pos, take);
        c->pos += take;
        if (nl) break;
    }
    while (line->len && (line->data[line->len - 1] == '\n' || line->data[line->len - 1] == '\r'))
        line->data[--line->len] = '\0';
    if (!c->quiet) conn_log(c, 0, line->data);
    return (int)line->len;
}

int conn_read_exact(conn_t *c, char *dst, size_t n) {
    while (n) {
        ssize_t r;
        if (c->pos < c->len) {
            size_t k = c->len - c->pos;
            if (k > n) k = n;
            memcpy(dst, c->buf + c->pos, k);
            c->pos += k;
            dst += k;
            n -= k;
            continue;
        }
        r = recv(c->fd, dst, n, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        dst += r;
        n -= (size_t)r;
    }
    return 0;
}

int conn_send(conn_t *c, const void *data, size_t n) {
    const char *p = data;
    while (n) {
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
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
    if (!c->quiet) {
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
