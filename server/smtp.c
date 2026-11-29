/*
 * SMTP submission server (RFC 5321 + AUTH PLAIN RFC 4954).
 * Accepts mail only from authenticated local users, and only for local
 * recipients @g_domain (no relaying). Each recipient gets its own copy in
 * their INBOX.
 */
#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define MAX_RCPT 100
#define MAX_MSG (25 * 1024 * 1024)

/* Parse "FROM:<addr>" / "TO:<addr>" into a lowercase address. */
static int parse_path(const char *arg, const char *kw, char *out, size_t n) {
    size_t kl = strlen(kw), l;
    const char *e;
    if (strncasecmp(arg, kw, kl) != 0) return 0;
    arg += kl;
    while (*arg == ' ') arg++;
    if (*arg != '<') return 0;
    arg++;
    e = strchr(arg, '>');
    if (!e) return 0;
    l = (size_t)(e - arg);
    if (l == 0 || l >= n) return 0;
    memcpy(out, arg, l);
    out[l] = '\0';
    str_lower(out);
    return 1;
}

static int split_address(const char *a, char *user, size_t un, const char **domain) {
    const char *at = strchr(a, '@');
    size_t l;
    if (!at || at == a || !at[1]) return 0;
    l = (size_t)(at - a);
    if (l >= un) return 0;
    memcpy(user, a, l);
    user[l] = '\0';
    *domain = at + 1;
    return 1;
}

static void do_auth_plain(conn_t *c, sbuf *line, const char *arg, char *auth, size_t an) {
    const char *resp = arg + 5;
    char cred[512], user[64] = "", pass[128] = "";
    unsigned char *dec, *z1, *z2;
    size_t dl;
    while (*resp == ' ') resp++;
    if (!*resp) {
        conn_printf(c, "334 \r\n");
        c->quiet = 1;
        if (conn_getline(c, line) < 0) {
            c->quiet = 0;
            return;
        }
        c->quiet = 0;
        conn_log(c, 0, "********");
        resp = line->data;
    }
    snprintf(cred, sizeof cred, "%s", resp);
    if (!strcmp(cred, "*")) {
        conn_printf(c, "501 5.0.0 Authentication cancelled\r\n");
        return;
    }
    /* decoded form: authzid \0 authcid \0 password */
    dec = b64_decode(cred, strlen(cred), &dl);
    z1 = memchr(dec, 0, dl);
    if (z1) {
        z2 = memchr(z1 + 1, 0, dl - (size_t)(z1 + 1 - dec));
        if (z2) {
            size_t ul = (size_t)(z2 - (z1 + 1)), pl = dl - (size_t)(z2 + 1 - dec);
            if (ul < sizeof user && pl < sizeof pass) {
                memcpy(user, z1 + 1, ul);
                user[ul] = '\0';
                memcpy(pass, z2 + 1, pl);
                pass[pl] = '\0';
            }
        }
    }
    free(dec);
    str_lower(user);
    if (user[0] && user_check(user, pass)) {
        snprintf(auth, an, "%s", user);
        conn_printf(c, "235 2.7.0 Authentication successful\r\n");
    } else {
        conn_printf(c, "535 5.7.8 Authentication credentials invalid\r\n");
    }
}

void handle_smtp(int fd, const char *peer) {
    conn_t c;
    char tag[96], helo[128] = "", auth[64] = "", from[256] = "";
    static char rcpt[MAX_RCPT][256];
    int nr = 0;
    sbuf line, data;

    snprintf(tag, sizeof tag, "SMTP %s", peer);
    conn_init(&c, fd, tag, 1);
    sb_init(&line);
    sb_init(&data);
    log_line("[%s] connection opened", tag);
    conn_printf(&c, "220 %s ESMTP Inlook mail server ready\r\n", g_domain);

    while (conn_getline(&c, &line) >= 0) {
        char *verb = line.data, *arg = strchr(verb, ' '), addr[256];
        if (arg) {
            *arg++ = '\0';
            while (*arg == ' ') arg++;
        } else {
            arg = verb + strlen(verb);
        }

        if (!strcasecmp(verb, "EHLO") || !strcasecmp(verb, "HELO")) {
            if (!*arg) {
                conn_printf(&c, "501 5.5.4 Syntax: %s hostname\r\n", verb);
                continue;
            }
            snprintf(helo, sizeof helo, "%s", arg);
            from[0] = '\0';
            nr = 0;
            if (!strcasecmp(verb, "EHLO"))
                conn_printf(&c, "250-%s Hello %s [%s]\r\n250-SIZE %d\r\n250-8BITMIME\r\n"
                                "250-AUTH PLAIN\r\n250 ENHANCEDSTATUSCODES\r\n",
                            g_domain, helo, peer, MAX_MSG);
            else
                conn_printf(&c, "250 %s Hello %s\r\n", g_domain, helo);

        } else if (!strcasecmp(verb, "AUTH")) {
            if (!helo[0]) conn_printf(&c, "503 5.5.1 Send EHLO first\r\n");
            else if (auth[0]) conn_printf(&c, "503 5.5.1 Already authenticated\r\n");
            else if (strncasecmp(arg, "PLAIN", 5) != 0) conn_printf(&c, "504 5.5.4 Unsupported authentication mechanism\r\n");
            else do_auth_plain(&c, &line, arg, auth, sizeof auth);

        } else if (!strcasecmp(verb, "MAIL")) {
            char expect[256];
            const char *sz;
            snprintf(expect, sizeof expect, "%s@%s", auth, g_domain);
            if (!helo[0]) conn_printf(&c, "503 5.5.1 Send EHLO first\r\n");
            else if (!auth[0]) conn_printf(&c, "530 5.7.0 Authentication required\r\n");
            else if (from[0]) conn_printf(&c, "503 5.5.1 Sender already specified\r\n");
            else if (!parse_path(arg, "FROM:", addr, sizeof addr)) conn_printf(&c, "501 5.1.7 Syntax: MAIL FROM:<address>\r\n");
            else if (strcasecmp(addr, expect) != 0)
                conn_printf(&c, "553 5.7.1 Sender <%s> not owned by user %s\r\n", addr, auth);
            else if ((sz = strcasestr(arg, "SIZE=")) != NULL && strtol(sz + 5, NULL, 10) > MAX_MSG)
                conn_printf(&c, "552 5.3.4 Message size exceeds fixed limit\r\n");
            else {
                snprintf(from, sizeof from, "%s", addr);
                nr = 0;
                conn_printf(&c, "250 2.1.0 Sender <%s> OK\r\n", from);
            }

        } else if (!strcasecmp(verb, "RCPT")) {
            char user[64];
            const char *dom;
            if (!from[0]) conn_printf(&c, "503 5.5.1 Need MAIL command first\r\n");
            else if (!parse_path(arg, "TO:", addr, sizeof addr)) conn_printf(&c, "501 5.1.3 Syntax: RCPT TO:<address>\r\n");
            else if (!split_address(addr, user, sizeof user, &dom)) conn_printf(&c, "501 5.1.3 Bad recipient address syntax\r\n");
            else if (strcasecmp(dom, g_domain) != 0)
                conn_printf(&c, "550 5.7.1 <%s>: Relaying denied, this server only handles @%s\r\n", addr, g_domain);
            else if (!user_exists(user))
                conn_printf(&c, "550 5.1.1 <%s>: Recipient address rejected: User unknown\r\n", addr);
            else if (nr >= MAX_RCPT) conn_printf(&c, "452 4.5.3 Too many recipients\r\n");
            else {
                int i, dup = 0;
                for (i = 0; i < nr; i++)
                    if (!strcmp(rcpt[i], addr)) dup = 1;
                if (!dup) snprintf(rcpt[nr++], sizeof rcpt[0], "%s", addr);
                conn_printf(&c, "250 2.1.5 Recipient <%s> OK\r\n", addr);
            }

        } else if (!strcasecmp(verb, "DATA")) {
            int r = 0, too_big = 0, i, ok = 0;
            char id[17], date[64], msg[96];
            sbuf full;
            if (!nr) {
                conn_printf(&c, "503 5.5.1 Need RCPT command first\r\n");
                continue;
            }
            conn_printf(&c, "354 End data with <CR><LF>.<CR><LF>\r\n");
            sb_clear(&data);
            c.quiet = 1;
            while ((r = conn_getline(&c, &line)) >= 0) {
                const char *p = line.data;
                size_t n = line.len;
                if (!strcmp(p, ".")) break;
                if (p[0] == '.') { /* undo dot-stuffing */
                    p++;
                    n--;
                }
                if (data.len + n + 2 > MAX_MSG) too_big = 1;
                else {
                    sb_append(&data, p, n);
                    sb_append(&data, "\r\n", 2);
                }
            }
            c.quiet = 0;
            if (r < 0) break;
            snprintf(msg, sizeof msg, "<message data: %zu bytes>", data.len);
            conn_log(&c, 0, msg);
            conn_log(&c, 0, ".");
            if (too_big) {
                conn_printf(&c, "552 5.3.4 Message size exceeds fixed limit\r\n");
                from[0] = '\0';
                nr = 0;
                continue;
            }

            /* trace headers added by the receiving server, then deliver */
            random_hex(id, 8);
            rfc5322_date(date, sizeof date);
            sb_init(&full);
            sb_printf(&full, "Return-Path: <%s>\r\nReceived: from %s (%s)\r\n\tby %s (Inlook SMTP) with ESMTPA id %s;\r\n\t%s\r\n",
                      from, helo, peer, g_domain, id, date);
            sb_append(&full, data.data, data.len);
            for (i = 0; i < nr; i++) {
                char user[64];
                const char *dom;
                unsigned uid;
                if (split_address(rcpt[i], user, sizeof user, &dom) &&
                    store_add(user, "INBOX", full.data, full.len, 0, &uid) == 0) {
                    ok++;
                    log_line("[%s] delivered %s -> %s (INBOX uid %u, %zu bytes)", tag, id, rcpt[i], uid, full.len);
                } else {
                    log_line("[%s] delivery of %s to %s FAILED", tag, id, rcpt[i]);
                }
            }
            sb_free(&full);
            if (ok == nr) conn_printf(&c, "250 2.0.0 OK: message %s delivered to %d recipient(s)\r\n", id, ok);
            else conn_printf(&c, "451 4.3.0 Local delivery failed for %d recipient(s)\r\n", nr - ok);
            from[0] = '\0';
            nr = 0;

        } else if (!strcasecmp(verb, "RSET")) {
            from[0] = '\0';
            nr = 0;
            conn_printf(&c, "250 2.0.0 OK\r\n");
        } else if (!strcasecmp(verb, "NOOP")) {
            conn_printf(&c, "250 2.0.0 OK\r\n");
        } else if (!strcasecmp(verb, "VRFY")) {
            conn_printf(&c, "252 2.5.0 Cannot VRFY user\r\n");
        } else if (!strcasecmp(verb, "HELP")) {
            conn_printf(&c, "214 2.0.0 Commands: EHLO HELO AUTH MAIL RCPT DATA RSET NOOP QUIT\r\n");
        } else if (!strcasecmp(verb, "QUIT")) {
            conn_printf(&c, "221 2.0.0 Bye\r\n");
            break;
        } else {
            conn_printf(&c, "500 5.5.2 Command not recognized\r\n");
        }
    }
    log_line("[%s] connection closed", tag);
    sb_free(&line);
    sb_free(&data);
}
