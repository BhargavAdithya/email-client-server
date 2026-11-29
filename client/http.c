#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <sys/socket.h>

#define MAX_BODY (25 * 1024 * 1024)

static int hexv(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return 0;
}

static void url_decode(char *s) {
    char *o = s;
    while (*s) {
        if (*s == '+') {
            *o++ = ' ';
            s++;
        } else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            *o++ = (char)(hexv(s[1]) * 16 + hexv(s[2]));
            s += 3;
        } else {
            *o++ = *s++;
        }
    }
    *o = '\0';
}

void form_parse(form_t *f, char *s) {
    f->n = 0;
    while (s && *s && f->n < MAX_KV) {
        char *amp = strchr(s, '&'), *eq;
        if (amp) *amp = '\0';
        eq = strchr(s, '=');
        if (eq) {
            *eq = '\0';
            url_decode(s);
            url_decode(eq + 1);
            f->kv[f->n].key = s;
            f->kv[f->n].val = eq + 1;
            f->n++;
        }
        s = amp ? amp + 1 : NULL;
    }
}

const char *form_get(const form_t *f, const char *key) {
    int i;
    for (i = 0; i < f->n; i++)
        if (!strcmp(f->kv[i].key, key)) return f->kv[i].val;
    return NULL;
}

static void parse_cookie(const char *line, size_t l, char *sid, size_t sn) {
    char tmp[2048];
    char *p;
    if (l >= sizeof tmp) l = sizeof tmp - 1;
    memcpy(tmp, line, l);
    tmp[l] = '\0';
    for (p = tmp; (p = strstr(p, "sid=")) != NULL; p += 4) {
        if (p > tmp && (p[-1] == ' ' || p[-1] == ';' || p[-1] == ':')) {
            size_t o = 0;
            p += 4;
            while (isxdigit((unsigned char)*p) && o + 1 < sn) sid[o++] = *p++;
            sid[o] = '\0';
            return;
        }
    }
}

int http_read(int fd, http_req *r) {
    char buf[16384], url[4200];
    size_t hend = 0, cl = 0;
    char *e, *line, *next, *q;
    ssize_t n;

    memset(r, 0, sizeof *r);
    sb_init(&r->raw);
    for (;;) {
        n = recv(fd, buf, sizeof buf, 0);
        if (n <= 0) return -1;
        sb_append(&r->raw, buf, (size_t)n);
        e = memmem(r->raw.data, r->raw.len, "\r\n\r\n", 4);
        if (e) {
            hend = (size_t)(e - r->raw.data) + 4;
            break;
        }
        if (r->raw.len > 65536) return -1;
    }
    if (sscanf(r->raw.data, "%15s %4199s", r->method, url) != 2) return -1;
    q = strchr(url, '?');
    if (q) {
        *q = '\0';
        snprintf(r->query, sizeof r->query, "%s", q + 1);
    }
    if (strlen(url) >= sizeof r->path) return -1;
    memcpy(r->path, url, strlen(url) + 1);

    line = strstr(r->raw.data, "\r\n") + 2;
    while (line < r->raw.data + hend - 2) {
        next = strstr(line, "\r\n");
        if (!next) break;
        if (!strncasecmp(line, "Content-Length:", 15)) cl = strtoul(line + 15, NULL, 10);
        else if (!strncasecmp(line, "Cookie:", 7)) parse_cookie(line, (size_t)(next - line), r->sid, sizeof r->sid);
        line = next + 2;
    }
    if (cl > MAX_BODY) return -2;
    while (r->raw.len < hend + cl) {
        n = recv(fd, buf, sizeof buf, 0);
        if (n <= 0) return -1;
        sb_append(&r->raw, buf, (size_t)n);
    }
    r->body = r->raw.data + hend;
    r->body_len = cl;
    r->body[cl] = '\0';
    return 0;
}

static const char *status_text(int s) {
    switch (s) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 404: return "Not Found";
    case 413: return "Payload Too Large";
    case 502: return "Bad Gateway";
    default: return "Internal Server Error";
    }
}

static int send_all(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        c += w;
        n -= (size_t)w;
    }
    return 0;
}

void http_reply(int fd, int status, const char *ctype, const char *extra, const void *body, size_t len) {
    char h[3072];
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                     "Connection: close\r\n%s\r\n",
                     status, status_text(status), ctype, len, extra ? extra : "");
    if (n < 0 || (size_t)n >= sizeof h) return;
    if (send_all(fd, h, (size_t)n) == 0 && len) send_all(fd, body, len);
}

void http_json(int fd, int status, const char *extra, sbuf *b) {
    http_reply(fd, status, "application/json; charset=utf-8", extra, b->data, b->len);
}

void http_error(int fd, int status, const char *msg) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"error\":");
    sb_json_str(&b, msg);
    sb_puts(&b, "}");
    http_json(fd, status, NULL, &b);
    sb_free(&b);
}

void http_file(int fd, const char *name, const char *ctype) {
    char p[700];
    size_t len;
    char *d;
    snprintf(p, sizeof p, "%s/%s", g_webdir, name);
    d = read_file(p, &len);
    if (!d) {
        http_error(fd, 404, "File not found (check --web directory)");
        return;
    }
    http_reply(fd, 200, ctype, NULL, d, len);
    free(d);
}
