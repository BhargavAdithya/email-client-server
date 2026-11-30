#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/time.h>

/* ---------- sbuf ---------- */

static void sb_grow(sbuf *b, size_t need) {
    size_t nc;
    char *p;
    if (b->data && b->len + need + 1 <= b->cap) return;
    nc = b->cap ? b->cap : 256;
    while (nc < b->len + need + 1) nc *= 2;
    p = realloc(b->data, nc);
    if (!p) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    b->data = p;
    b->cap = nc;
}

void sb_init(sbuf *b) {
    b->data = NULL;
    b->len = b->cap = 0;
    sb_grow(b, 0);
    b->data[0] = '\0';
}

void sb_free(sbuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

void sb_clear(sbuf *b) {
    b->len = 0;
    if (b->data) b->data[0] = '\0';
}

void sb_append(sbuf *b, const void *p, size_t n) {
    sb_grow(b, n);
    if (n) memcpy(b->data + b->len, p, n);
    b->len += n;
    b->data[b->len] = '\0';
}

void sb_puts(sbuf *b, const char *s) { sb_append(b, s, strlen(s)); }

void sb_vprintf(sbuf *b, const char *fmt, va_list ap) {
    va_list cp;
    int n;
    va_copy(cp, ap);
    n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    if (n < 0) return;
    sb_grow(b, (size_t)n);
    vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap);
    b->len += (size_t)n;
}

void sb_printf(sbuf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    sb_vprintf(b, fmt, ap);
    va_end(ap);
}

void sb_json_strn(sbuf *b, const char *s, size_t n) {
    size_t i, start = 0;
    char esc[8];
    sb_append(b, "\"", 1);
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        const char *rep = NULL;
        if (c == '"') rep = "\\\"";
        else if (c == '\\') rep = "\\\\";
        else if (c == '\n') rep = "\\n";
        else if (c == '\r') rep = "\\r";
        else if (c == '\t') rep = "\\t";
        else if (c == '<') rep = "\\u003c";
        else if (c < 0x20) {
            snprintf(esc, sizeof esc, "\\u%04x", c);
            rep = esc;
        }
        if (rep) {
            sb_append(b, s + start, i - start);
            sb_puts(b, rep);
            start = i + 1;
        }
    }
    sb_append(b, s + start, n - start);
    sb_append(b, "\"", 1);
}

void sb_json_str(sbuf *b, const char *s) { sb_json_strn(b, s ? s : "", s ? strlen(s) : 0); }

/* ---------- base64 ---------- */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *b64_encode(const unsigned char *in, size_t n, int wrap, size_t *outlen) {
    sbuf b;
    size_t i;
    int col = 0;
    sb_init(&b);
    for (i = 0; i < n; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        char q[4];
        if (i + 1 < n) v |= (unsigned)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        q[0] = B64[(v >> 18) & 63];
        q[1] = B64[(v >> 12) & 63];
        q[2] = i + 1 < n ? B64[(v >> 6) & 63] : '=';
        q[3] = i + 2 < n ? B64[v & 63] : '=';
        sb_append(&b, q, 4);
        col += 4;
        if (wrap && col >= 76) {
            sb_append(&b, "\r\n", 2);
            col = 0;
        }
    }
    if (wrap && col > 0) sb_append(&b, "\r\n", 2);
    if (outlen) *outlen = b.len;
    return b.data;
}

unsigned char *b64_decode(const char *in, size_t n, size_t *outlen) {
    unsigned char *out = malloc(n / 4 * 3 + 4);
    size_t i, o = 0;
    unsigned v = 0;
    int bits = 0;
    if (!out) {
        fprintf(stderr, "out of memory\n");
        exit(1);
    }
    for (i = 0; i < n; i++) {
        int c = (unsigned char)in[i], d;
        if (c >= 'A' && c <= 'Z') d = c - 'A';
        else if (c >= 'a' && c <= 'z') d = c - 'a' + 26;
        else if (c >= '0' && c <= '9') d = c - '0' + 52;
        else if (c == '+' || c == '-') d = 62;
        else if (c == '/' || c == '_') d = 63;
        else continue; /* skip '=', whitespace and line breaks */
        v = (v << 6) | (unsigned)d;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (unsigned char)((v >> bits) & 0xFF);
        }
    }
    out[o] = '\0';
    if (outlen) *outlen = o;
    return out;
}

void dot_stuff(sbuf *out, const char *data, size_t len) {
    size_t i = 0;
    while (i < len) {
        const char *nl = memchr(data + i, '\n', len - i);
        size_t end = nl ? (size_t)(nl - data) : len;
        size_t l = end - i;
        if (l > 0 && data[i + l - 1] == '\r') l--;
        if (l > 0 && data[i] == '.') sb_append(out, ".", 1);
        sb_append(out, data + i, l);
        sb_append(out, "\r\n", 2);
        i = nl ? end + 1 : len;
    }
}

/* ---------- files ---------- */

int mkdir_p(const char *path) {
    char tmp[1024];
    size_t i, n = strlen(path);
    if (n == 0 || n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    for (i = 1; i <= n; i++) {
        if (tmp[i] == '/' || tmp[i] == '\0') {
            char c = tmp[i];
            tmp[i] = '\0';
            if (mkdir(tmp, 0700) != 0 && errno != EEXIST) return -1;
            tmp[i] = c;
        }
    }
    return 0;
}

char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    sbuf b;
    char buf[65536];
    size_t r;
    if (!f) return NULL;
    sb_init(&b);
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) sb_append(&b, buf, r);
    fclose(f);
    if (len) *len = b.len;
    return b.data;
}

/* Write to a temp file then rename, so readers never see a half-written file. */
int write_file_atomic(const char *path, const void *data, size_t len) {
    char tmp[1100], rnd[9];
    FILE *f;
    random_hex(rnd, 4);
    snprintf(tmp, sizeof tmp, "%s.tmp%s", path, rnd);
    f = fopen(tmp, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        unlink(tmp);
        return -1;
    }
    if (fclose(f) != 0 || rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

/* ---------- misc ---------- */

int g_log_enabled = 1;

void log_line(const char *fmt, ...) {
    char ts[32], msg[1200];
    time_t t = time(NULL);
    struct tm tm;
    va_list ap;
    if (!g_log_enabled) return;
    localtime_r(&t, &tm);
    strftime(ts, sizeof ts, "%H:%M:%S", &tm);
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    printf("%s %s\n", ts, msg);
    fflush(stdout);
}

void random_hex(char *out, size_t nbytes) {
    unsigned char buf[64];
    size_t i;
    int fd;
    if (nbytes > sizeof buf) nbytes = sizeof buf;
    fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, buf, nbytes) != (ssize_t)nbytes) {
        struct timeval tv;
        gettimeofday(&tv, NULL);
        srand((unsigned)(tv.tv_usec ^ tv.tv_sec ^ getpid()));
        for (i = 0; i < nbytes; i++) buf[i] = (unsigned char)(rand() & 0xff);
    }
    if (fd >= 0) close(fd);
    for (i = 0; i < nbytes; i++) snprintf(out + 2 * i, 3, "%02x", buf[i]);
    out[2 * nbytes] = '\0';
}

void rfc5322_date(char *buf, size_t n) {
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, n, "%a, %d %b %Y %H:%M:%S %z", &tm);
}

/* 1-31 chars: lowercase letters, digits, '.', '_', '-'; must start with letter/digit. */
int valid_username(const char *s) {
    size_t i, n = strlen(s);
    if (n == 0 || n > 31) return 0;
    if (!islower((unsigned char)s[0]) && !isdigit((unsigned char)s[0])) return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(islower(c) || isdigit(c) || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

void str_lower(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}
