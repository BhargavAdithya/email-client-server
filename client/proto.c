/* Client side of SMTP, IMAP and POP3 - talks to the mail server over TCP. */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <unistd.h>

static void make_tag(char *tag, size_t n, const char *proto, int port) {
    snprintf(tag, n, "%s %s:%d", proto, g_server, port);
}

/* Explain why a connection ended in the middle of an operation: the server
 * crashed or was stopped (closed / BYE), the network failed, or no answer came. */
static void lost(const conn_t *c, const char *bye, char *err, size_t en) {
    if (bye && *bye) snprintf(err, en, "The connection to the mail server was lost (the server said: %s).", bye);
    else snprintf(err, en, "The connection to the mail server was lost (%s).",
                  c->err == CONN_CLOSED ? "the server closed it - it may have stopped or crashed" : conn_err_text(c->err));
}

/* A broken IMAP connection is closed at once, so nothing waits on it again
 * (for example the LOGOUT that normally ends a session). */
static void imap_drop(imap_c *m) {
    if (m->c.fd >= 0) close(m->c.fd);
    m->c.fd = -1;
}

static void no_connect(const char *proto, int port, const char *why, char *err, size_t en) {
    snprintf(err, en, "Cannot connect to the mail server %s:%d for %s (%s)", g_server, port, proto, why);
}

/* ===================== IMAP ===================== */

void imap_quote(sbuf *b, const char *s) {
    sb_append(b, "\"", 1);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') sb_append(b, "\\", 1);
        sb_append(b, s, 1);
    }
    sb_append(b, "\"", 1);
}

int imap_connect(imap_c *m, char *err, size_t en) {
    char tag[320];
    char why[200];
    sbuf l;
    int fd = tcp_connect(g_server, g_imap_port, why, sizeof why);
    m->c.fd = -1;
    m->bye[0] = '\0';
    if (fd < 0) {
        no_connect("IMAP", g_imap_port, why, err, en);
        return -1;
    }
    set_timeouts(fd, 30); /* no reply within 30 s = the server is gone */
    make_tag(tag, sizeof tag, "IMAP", g_imap_port);
    conn_init(&m->c, fd, tag, 0);
    m->tagn = 0;
    sb_init(&l);
    if (conn_getline(&m->c, &l) < 0 || strncmp(l.data, "* OK", 4) != 0) {
        if (m->c.err) lost(&m->c, NULL, err, en);
        else if (!strncmp(l.data, "* BYE ", 6)) snprintf(err, en, "%s", l.data + 6);
        else snprintf(err, en, "Unexpected IMAP greeting from %s:%d", g_server, g_imap_port);
        sb_free(&l);
        close(fd);
        m->c.fd = -1;
        return -1;
    }
    sb_free(&l);
    return 0;
}

static int read_literal(imap_c *m, sbuf *out, size_t n) {
    char buf[16384], msg[64];
    size_t left = n;
    while (left) {
        size_t k = left < sizeof buf ? left : sizeof buf;
        if (conn_read_exact(&m->c, buf, k) < 0) return -1;
        sb_append(out, buf, k);
        left -= k;
    }
    snprintf(msg, sizeof msg, "<literal: %zu bytes>", n);
    conn_log(&m->c, 0, msg);
    return 0;
}

/* Read responses until the tagged one. 1 = OK, 0 = NO/BAD (err set), -1 = I/O. */
static int imap_wait(imap_c *m, const char *tag, imap_cb cb, void *ctx, char *err, size_t en) {
    sbuf line, lit, rest;
    size_t tl = strlen(tag);
    int rc = -1;
    sb_init(&line);
    sb_init(&lit);
    sb_init(&rest);
    for (;;) {
        if (conn_getline(&m->c, &line) < 0) {
            lost(&m->c, m->bye, err, en);
            imap_drop(m);
            break;
        }
        if (!strncmp(line.data, "* BYE ", 6)) snprintf(m->bye, sizeof m->bye, "%s", line.data + 6);
        if (!strncmp(line.data, tag, tl) && line.data[tl] == ' ') {
            const char *st = line.data + tl + 1;
            if (!strncmp(st, "OK", 2)) {
                rc = 1;
                snprintf(m->ok, sizeof m->ok, "%s", st); /* e.g. "OK [APPENDUID 17 4] ..." */
            }
            else {
                rc = 0;
                if (!strncmp(st, "NO ", 3)) st += 3;
                else if (!strncmp(st, "BAD ", 4)) st += 4;
                snprintf(err, en, "%s", st);
            }
            break;
        }
        sb_clear(&lit);
        if (line.len > 2 && line.data[line.len - 1] == '}') {
            char *ob = strrchr(line.data, '{');
            if (ob) {
                if (read_literal(m, &lit, strtoul(ob + 1, NULL, 10)) < 0) {
                    lost(&m->c, NULL, err, en);
        imap_drop(m);
                    break;
                }
                /* the rest of this response line (normally just ")") */
                for (;;) {
                    if (conn_getline(&m->c, &rest) < 0) {
                        lost(&m->c, NULL, err, en);
        imap_drop(m);
                        goto done;
                    }
                    if (rest.len > 2 && rest.data[rest.len - 1] == '}' && (ob = strrchr(rest.data, '{')) != NULL) {
                        sbuf skip;
                        sb_init(&skip);
                        read_literal(m, &skip, strtoul(ob + 1, NULL, 10));
                        sb_free(&skip);
                        continue;
                    }
                    break;
                }
            }
        }
        if (cb) cb(ctx, line.data, lit.len ? lit.data : NULL, lit.len);
    }
done:
    sb_free(&line);
    sb_free(&lit);
    sb_free(&rest);
    return rc;
}

int imap_cmd(imap_c *m, imap_cb cb, void *ctx, char *err, size_t en, const char *fmt, ...) {
    char tag[16];
    sbuf cmd;
    va_list ap;
    int rc;
    if (m->c.fd < 0) {
        snprintf(err, en, "Not connected to IMAP server");
        return -1;
    }
    snprintf(tag, sizeof tag, "A%03d", ++m->tagn);
    sb_init(&cmd);
    va_start(ap, fmt);
    sb_vprintf(&cmd, fmt, ap);
    va_end(ap);
    rc = conn_printf(&m->c, "%s %s\r\n", tag, cmd.data);
    sb_free(&cmd);
    if (rc < 0) {
        lost(&m->c, NULL, err, en);
        imap_drop(m);
        return -1;
    }
    return imap_wait(m, tag, cb, ctx, err, en);
}

int imap_login(imap_c *m, const char *user, const char *pass, char *err, size_t en) {
    sbuf a;
    int rc;
    sb_init(&a);
    imap_quote(&a, user);
    sb_puts(&a, " ");
    imap_quote(&a, pass);
    rc = imap_cmd(m, NULL, NULL, err, en, "LOGIN %s", a.data);
    sb_free(&a);
    return rc;
}

int imap_append(imap_c *m, const char *folder, const char *flags, const char *data, size_t len, char *err, size_t en) {
    char tag[16], msg[64];
    sbuf l;
    snprintf(tag, sizeof tag, "A%03d", ++m->tagn);
    if (conn_printf(&m->c, "%s APPEND %s (%s) {%zu}\r\n", tag, folder, flags, len) < 0) {
        lost(&m->c, NULL, err, en);
        imap_drop(m);
        return -1;
    }
    sb_init(&l);
    if (conn_getline(&m->c, &l) < 0) {
        lost(&m->c, NULL, err, en);
        imap_drop(m);
        sb_free(&l);
        return -1;
    }
    if (l.data[0] != '+') { /* server refused the literal */
        snprintf(err, en, "%s", l.data);
        sb_free(&l);
        return 0;
    }
    sb_free(&l);
    if (conn_send(&m->c, data, len) < 0 || conn_send(&m->c, "\r\n", 2) < 0) {
        lost(&m->c, NULL, err, en);
        imap_drop(m);
        return -1;
    }
    snprintf(msg, sizeof msg, "<literal: %zu bytes>", len);
    conn_log(&m->c, 1, msg);
    return imap_wait(m, tag, NULL, NULL, err, en);
}

void imap_logout(imap_c *m) {
    char err[128];
    if (m->c.fd < 0) return;
    imap_cmd(m, NULL, NULL, err, sizeof err, "LOGOUT");
    close(m->c.fd);
    m->c.fd = -1;
}

/* ===================== SMTP ===================== */

/* Read a (possibly multi-line) reply; returns the 3-digit code or -1. */
static int smtp_reply(conn_t *c, sbuf *l, char *last, size_t ln) {
    for (;;) {
        if (conn_getline(c, l) < 0) {
            lost(c, NULL, last, ln);
            return -1;
        }
        if (l->len < 4 || l->data[3] != '-') {
            snprintf(last, ln, "%s", l->data);
            return atoi(l->data);
        }
    }
}

int smtp_send(const char *user, const char *pass, const char *from, char rcpts[][256], int nr,
              const char *msg, size_t len, char *err, size_t en) {
    char tag[320], hn[256], last[512] = "", scratch[512], why[200];
    unsigned char cred[300];
    size_t ul = strlen(user), pl = strlen(pass);
    sbuf l, d;
    conn_t c;
    int fd, i, code, ok = -1;
    char *b64;

    fd = tcp_connect(g_server, g_smtp_port, why, sizeof why);
    if (fd < 0) {
        no_connect("SMTP", g_smtp_port, why, err, en);
        return -1;
    }
    set_timeouts(fd, 60); /* sending a large message may take a while */
    make_tag(tag, sizeof tag, "SMTP", g_smtp_port);
    conn_init(&c, fd, tag, 0);
    sb_init(&l);
    sb_init(&d);

    if (smtp_reply(&c, &l, last, sizeof last) != 220) goto done;
    if (gethostname(hn, sizeof hn) != 0) snprintf(hn, sizeof hn, "localhost");
    hn[sizeof hn - 1] = '\0';
    conn_printf(&c, "EHLO %s\r\n", hn);
    if (smtp_reply(&c, &l, last, sizeof last) != 250) goto done;

    /* AUTH PLAIN: base64("\0user\0password") */
    if (ul + pl + 2 > sizeof cred) {
        snprintf(last, sizeof last, "Credentials too long");
        goto done;
    }
    cred[0] = 0;
    memcpy(cred + 1, user, ul);
    cred[1 + ul] = 0;
    memcpy(cred + 2 + ul, pass, pl);
    b64 = b64_encode(cred, ul + pl + 2, 0, NULL);
    conn_printf(&c, "AUTH PLAIN %s\r\n", b64);
    free(b64);
    if (smtp_reply(&c, &l, last, sizeof last) != 235) goto done;

    conn_printf(&c, "MAIL FROM:<%s> SIZE=%zu\r\n", from, len);
    if (smtp_reply(&c, &l, last, sizeof last) != 250) goto done;
    for (i = 0; i < nr; i++) {
        conn_printf(&c, "RCPT TO:<%s>\r\n", rcpts[i]);
        code = smtp_reply(&c, &l, last, sizeof last);
        if (code != 250 && code != 251) goto done;
    }
    conn_printf(&c, "DATA\r\n");
    if (smtp_reply(&c, &l, last, sizeof last) != 354) goto done;

    dot_stuff(&d, msg, len);
    sb_puts(&d, ".\r\n");
    if (conn_send(&c, d.data, d.len) < 0) {
        lost(&c, NULL, last, sizeof last);
        goto done;
    }
    snprintf(scratch, sizeof scratch, "<message data: %zu bytes>", len);
    conn_log(&c, 1, scratch);
    conn_log(&c, 1, ".");
    if (smtp_reply(&c, &l, last, sizeof last) != 250) goto done;
    ok = 0;

done:
    conn_printf(&c, "QUIT\r\n");
    if (ok == 0) smtp_reply(&c, &l, scratch, sizeof scratch);
    else snprintf(err, en, "%s", last);
    sb_free(&l);
    sb_free(&d);
    close(fd);
    return ok;
}

/* ===================== POP3 ===================== */

static int pop_ok(conn_t *c, sbuf *l, char *err, size_t en) {
    if (conn_getline(c, l) < 0) {
        lost(c, NULL, err, en);
        return 0;
    }
    if (strncmp(l->data, "+OK", 3) != 0) {
        snprintf(err, en, "%s", !strncmp(l->data, "-ERR ", 5) ? l->data + 5 : l->data);
        return 0;
    }
    return 1;
}

/*
 * Download every INBOX message not yet stored locally (local copy, keyed by
 * UIDL). If keep == 0, messages are also deleted from the server (DELE+QUIT).
 */
int pop3_download(const char *user, const char *pass, const char *dir, int keep,
                  int *downloaded, int *deleted, int *total, char *err, size_t en) {
    char tag[320], why[200];
    int fd, i, n = 0, cap = 0, ok = -1;
    int *nums = NULL;
    char (*ids)[80] = NULL;
    conn_t c;
    sbuf l, msg;

    *downloaded = *deleted = *total = 0;
    fd = tcp_connect(g_server, g_pop3_port, why, sizeof why);
    if (fd < 0) {
        no_connect("POP3", g_pop3_port, why, err, en);
        return -1;
    }
    set_timeouts(fd, 60);
    make_tag(tag, sizeof tag, "POP3", g_pop3_port);
    conn_init(&c, fd, tag, 0);
    sb_init(&l);
    sb_init(&msg);

    if (!pop_ok(&c, &l, err, en)) goto done;
    conn_printf(&c, "USER %s\r\n", user);
    if (!pop_ok(&c, &l, err, en)) goto done;
    conn_printf(&c, "PASS %s\r\n", pass);
    if (!pop_ok(&c, &l, err, en)) goto done;
    conn_printf(&c, "UIDL\r\n");
    if (!pop_ok(&c, &l, err, en)) goto done;
    for (;;) {
        int num;
        char id[80];
        if (conn_getline(&c, &l) < 0) {
            lost(&c, NULL, err, en);
            goto done;
        }
        if (!strcmp(l.data, ".")) break;
        if (sscanf(l.data, "%d %79s", &num, id) != 2) continue;
        if (n == cap) {
            int *nn;
            char (*ni)[80];
            cap = cap ? cap * 2 : 32;
            nn = realloc(nums, (size_t)cap * sizeof *nums);
            if (!nn) goto done;
            nums = nn;
            ni = realloc(ids, (size_t)cap * sizeof *ids);
            if (!ni) goto done;
            ids = ni;
        }
        nums[n] = num;
        snprintf(ids[n], sizeof ids[n], "%s", id);
        n++;
    }
    *total = n;
    if (mkdir_p(dir) != 0) {
        snprintf(err, en, "Cannot create local mail folder %s", dir);
        goto done;
    }

    for (i = 0; i < n; i++) {
        char safe[80], path[1000], note[80];
        size_t k;
        for (k = 0; ids[i][k]; k++) {
            char ch = ids[i][k];
            safe[k] = (isalnum((unsigned char)ch) || ch == '.' || ch == '-') ? ch : '_';
        }
        safe[k] = '\0';
        snprintf(path, sizeof path, "%s/%s.eml", dir, safe);

        if (access(path, F_OK) != 0) { /* not downloaded yet */
            conn_printf(&c, "RETR %d\r\n", nums[i]);
            if (!pop_ok(&c, &l, err, en)) goto done;
            sb_clear(&msg);
            c.quiet = 1;
            for (;;) {
                const char *p;
                size_t pl;
                if (conn_getline(&c, &l) < 0) {
                    c.quiet = 0;
                    lost(&c, NULL, err, en);
                    goto done;
                }
                if (!strcmp(l.data, ".")) break;
                p = l.data;
                pl = l.len;
                if (p[0] == '.') { /* undo dot-stuffing */
                    p++;
                    pl--;
                }
                sb_append(&msg, p, pl);
                sb_append(&msg, "\r\n", 2);
            }
            c.quiet = 0;
            snprintf(note, sizeof note, "<message data: %zu bytes>", msg.len);
            conn_log(&c, 0, note);
            conn_log(&c, 0, ".");
            if (write_file_atomic(path, msg.data, msg.len) != 0) {
                snprintf(err, en, "Cannot write %s", path);
                goto done;
            }
            log_line("[%s] saved local copy %s", tag, path);
            (*downloaded)++;
        }
        if (!keep) {
            conn_printf(&c, "DELE %d\r\n", nums[i]);
            if (!pop_ok(&c, &l, err, en)) goto done;
            (*deleted)++;
        }
    }
    conn_printf(&c, "QUIT\r\n"); /* deletions are committed here */
    if (!pop_ok(&c, &l, err, en)) goto done;
    ok = 0;

done:
    if (ok != 0) *deleted = 0; /* without a clean QUIT the server deletes nothing */
    free(nums);
    free(ids);
    sb_free(&l);
    sb_free(&msg);
    close(fd);
    return ok;
}
