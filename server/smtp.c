/*
 * SMTP submission server (RFC 5321, AUTH PLAIN from RFC 4954).
 *
 * A typical session (C = client, S = server):
 *   S: 220 inlook.test ESMTP ready              greeting
 *   C: EHLO laptop                              "hello, what can you do?"
 *   S: 250-... 250 AUTH PLAIN ...               list of extensions
 *   C: AUTH PLAIN <base64 of \0user\0password>  sign in
 *   S: 235 Authentication successful
 *   C: MAIL FROM:<alice@inlook.test> SIZE=1234  the envelope sender
 *   C: RCPT TO:<bob@inlook.test>                one per recipient (To, Cc and Bcc)
 *   C: DATA                                     then the message, ending with "."
 *   S: 250 OK: message delivered
 *   C: QUIT
 *
 * Mail is accepted only from signed-in users, only as themselves, and only for
 * local recipients @g_domain (no relaying). Each recipient gets their own copy
 * in their INBOX, so what one person later deletes never affects another.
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

static void do_auth_plain(conn_t *c, sbuf *line, const char *arg, char *auth, size_t an) {
    const char *resp = arg + 5;
    char cred[512], login[300] = "", pass[128] = "", user[64];
    unsigned char *dec, *z1, *z2;
    size_t dl;
    while (*resp == ' ') resp++;
    if (!*resp) { /* the client sends the credentials on the next line */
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
            if (ul < sizeof login && pl < sizeof pass) {
                memcpy(login, z1 + 1, ul);
                login[ul] = '\0';
                memcpy(pass, z2 + 1, pl);
                pass[pl] = '\0';
            }
        }
    }
    free(dec);
    if (login[0] && account_check(login, pass, user, sizeof user)) {
        snprintf(auth, an, "%s", user);
        log_line("[%s] User %s@%s authenticated", c->tag, user, g_domain);
        conn_printf(c, "235 2.7.0 Authentication successful\r\n");
    } else {
        log_line("[%s] Authentication failed for '%s'", c->tag, login[0] ? login : "(malformed credentials)");
        auth_failed_delay();
        conn_printf(c, "535 5.7.8 Authentication credentials invalid\r\n");
    }
}

void handle_smtp(int fd, const char *peer) {
    conn_t c;
    char tag[96], helo[128] = "", auth[64] = "", from[256] = "";
    static char rcpt[MAX_RCPT][256];
    int nr = 0, clean = 0;
    sbuf line, data;

    snprintf(tag, sizeof tag, "SMTP %s", peer);
    conn_init(&c, fd, tag, 1);
    sb_init(&line);
    sb_init(&data);
    log_line("[%s] Client connected", tag);
    conn_printf(&c, "220 %s ESMTP Inlook mail server ready\r\n", g_domain);

    while (conn_next_command(&c, &line, IDLE_TIMEOUT) >= 0) {
        char *arg, addr[256];
        char *verb = split_verb(line.data, &arg);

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
            char user[64], dom[256];
            if (!from[0]) conn_printf(&c, "503 5.5.1 Need MAIL command first\r\n");
            else if (!parse_path(arg, "TO:", addr, sizeof addr)) conn_printf(&c, "501 5.1.3 Syntax: RCPT TO:<address>\r\n");
            else if (!split_email(addr, user, sizeof user, dom, sizeof dom)) conn_printf(&c, "501 5.1.3 Bad recipient address syntax\r\n");
            else if (strcmp(dom, g_domain) != 0)
                conn_printf(&c, "550 5.7.1 <%s>: Relaying denied, this server only handles @%s\r\n", addr, g_domain);
            else if (!account_exists(user)) {
                log_line("[%s] Rejected recipient %s: no such mailbox", tag, addr);
                conn_printf(&c, "550 5.1.1 <%s>: Recipient address rejected: User unknown\r\n", addr);
            } else if (nr >= MAX_RCPT) conn_printf(&c, "452 4.5.3 Too many recipients\r\n");
            else {
                int i, dup = 0;
                for (i = 0; i < nr; i++)
                    if (!strcmp(rcpt[i], addr)) dup = 1;
                if (!dup) snprintf(rcpt[nr++], sizeof rcpt[0], "%s", addr);
                conn_printf(&c, "250 2.1.5 Recipient <%s> OK\r\n", addr);
            }

        } else if (!strcasecmp(verb, "DATA")) {
            int r = 0, too_big = 0, i, ok = 0;
            char id[17], date[64], desc[400];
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
            if (r < 0) {
                log_error("[%s] Message from %s was not completed (%s); nothing delivered", tag, from, conn_err_text(c.err));
                break;
            }
            conn_log(&c, 0, "<message data> .");
            if (too_big) {
                log_line("[%s] Message from %s refused: larger than %d MB", tag, from, MAX_MSG / 1048576);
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
            describe_message(full.data, full.len, desc, sizeof desc);
            log_line("[%s] Message received from %s for %d recipient(s): %s", tag, from, nr, desc);
            for (i = 0; i < nr; i++) {
                char user[64], dom[256];
                unsigned uid;
                if (split_email(rcpt[i], user, sizeof user, dom, sizeof dom) &&
                    store_add(user, "INBOX", full.data, full.len, 0, &uid) == 0) {
                    ok++;
                    log_line("[%s]   Delivered to %s (stored in their INBOX as message UID %u)", tag, rcpt[i], uid);
                } else {
                    log_error("[%s]   Delivery to %s FAILED (could not write the mailbox)", tag, rcpt[i]);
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
            clean = 1;
            break;
        } else {
            conn_printf(&c, "500 5.5.2 Command not recognized\r\n");
        }
    }
    if (!clean) {
        if (c.err == CONN_STOPPED) conn_printf(&c, "421 4.3.2 %s Service shutting down, closing connection\r\n", g_domain);
        else if (c.err == CONN_TIMEOUT) conn_printf(&c, "421 4.4.2 %s Idle timeout, closing connection\r\n", g_domain);
        else if (c.err == CONN_TOOLONG) conn_printf(&c, "500 5.5.6 Line too long, closing connection\r\n");
    }
    log_disconnect(tag, clean, c.err, "");
    sb_free(&line);
    sb_free(&data);
}
