/*
 * POP3 server (RFC 1939) over the user's INBOX.
 *
 * POP3 is the "download and take home" protocol. It knows only one folder
 * (the Inbox) and a session has three states:
 *
 *   AUTHORIZATION   USER alice@inlook.test / PASS secret
 *   TRANSACTION     STAT, LIST, UIDL (list), RETR n (download), DELE n (mark),
 *                   RSET (unmark all), NOOP
 *   UPDATE          QUIT - only now are the DELE-marked messages really removed.
 *
 * If the connection breaks before QUIT, nothing is deleted, so an
 * interrupted download never loses mail. While a session is open the Inbox is
 * locked against other POP3 sessions, so two downloads cannot interfere.
 */
#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>

/* "3" -> index 2, if message 3 exists and is not marked deleted */
static int msg_index(const char *arg, int n, const int *del) {
    long i;
    if (!parse_int(arg, 1, n, &i) || del[i - 1]) return -1;
    return (int)i - 1;
}

void handle_pop3(int fd, const char *peer) {
    conn_t c;
    char tag[96], login[300] = "", user[64] = "", extra[160] = "";
    int authed = 0, lockfd = -1, n = 0, i, clean = 0;
    unsigned *uids = NULL, uv = 0;
    long *sizes = NULL;
    int *del = NULL;
    sbuf line;

    snprintf(tag, sizeof tag, "POP3 %s", peer);
    conn_init(&c, fd, tag, 1);
    sb_init(&line);
    log_line("[%s] Client connected", tag);
    conn_printf(&c, "+OK Inlook POP3 server ready\r\n");

    while (conn_next_command(&c, &line, IDLE_TIMEOUT) >= 0) {
        char *arg, *verb = split_verb(line.data, &arg);

        if (!strcasecmp(verb, "CAPA")) {
            conn_printf(&c, "+OK Capability list follows\r\nUSER\r\nUIDL\r\n.\r\n");
        } else if (!strcasecmp(verb, "QUIT")) {
            if (authed) { /* UPDATE state: commit the deletions */
                int d = 0;
                for (i = 0; i < n; i++)
                    if (del[i] && store_delete(user, "INBOX", uids[i]) == 0) d++;
                if (d) log_line("[%s] Removed %d message(s) from %s's INBOX on the server (DELE + QUIT)", tag, d, user);
                conn_printf(&c, "+OK Inlook POP3 server signing off (%d message(s) deleted)\r\n", d);
            } else {
                conn_printf(&c, "+OK Bye\r\n");
            }
            clean = 1;
            break;
        } else if (!authed) {
            if (!strcasecmp(verb, "USER")) {
                if (!*arg) {
                    conn_printf(&c, "-ERR Syntax: USER name\r\n");
                    continue;
                }
                snprintf(login, sizeof login, "%s", arg);
                conn_printf(&c, "+OK Send PASS\r\n");
            } else if (!strcasecmp(verb, "PASS")) {
                char lp[800];
                long total = 0;
                if (!login[0]) {
                    conn_printf(&c, "-ERR Send USER first\r\n");
                    continue;
                }
                if (!account_check(login, arg, user, sizeof user)) {
                    log_line("[%s] Authentication failed for '%s'", tag, login);
                    auth_failed_delay();
                    conn_printf(&c, "-ERR [AUTH] Invalid username or password\r\n");
                    login[0] = '\0';
                    continue;
                }
                /* RFC 1939: lock the maildrop for the session */
                user_dir(user, lp, sizeof lp);
                mkdir_p(lp);
                strncat(lp, "/.pop3.lock", sizeof lp - strlen(lp) - 1);
                lockfd = open(lp, O_RDWR | O_CREAT, 0600);
                if (lockfd < 0 || flock(lockfd, LOCK_EX | LOCK_NB) != 0) {
                    log_line("[%s] %s@%s signed in, but another POP3 session holds the Inbox lock", tag, user, g_domain);
                    conn_printf(&c, "-ERR [IN-USE] Maildrop is locked by another POP3 session\r\n");
                    if (lockfd >= 0) close(lockfd);
                    lockfd = -1;
                    continue;
                }
                n = store_list(user, "INBOX", &uids);
                sizes = calloc((size_t)n + 1, sizeof *sizes);
                del = calloc((size_t)n + 1, sizeof *del);
                for (i = 0; i < n; i++) {
                    sizes[i] = store_size(user, "INBOX", uids[i]);
                    total += sizes[i];
                }
                uv = store_uidvalidity(user, "INBOX");
                authed = 1;
                log_line("[%s] User %s@%s authenticated (POP3, %d message(s) in INBOX)", tag, user, g_domain, n);
                conn_printf(&c, "+OK Maildrop locked and ready, %d message(s) (%ld octets)\r\n", n, total);
            } else {
                conn_printf(&c, "-ERR Command not valid before login\r\n");
            }
        } else if (!strcasecmp(verb, "STAT")) {
            int cnt = 0;
            long sz = 0;
            for (i = 0; i < n; i++)
                if (!del[i]) {
                    cnt++;
                    sz += sizes[i];
                }
            conn_printf(&c, "+OK %d %ld\r\n", cnt, sz);
        } else if (!strcasecmp(verb, "LIST") || !strcasecmp(verb, "UIDL")) {
            int uidl = !strcasecmp(verb, "UIDL");
            if (*arg) {
                int k = msg_index(arg, n, del);
                if (k < 0) conn_printf(&c, "-ERR No such message\r\n");
                else if (uidl) conn_printf(&c, "+OK %d %u.%u\r\n", k + 1, uv, uids[k]);
                else conn_printf(&c, "+OK %d %ld\r\n", k + 1, sizes[k]);
            } else {
                sbuf out;
                sb_init(&out);
                sb_printf(&out, "+OK %s follows\r\n", uidl ? "Unique-ID listing" : "Scan listing");
                for (i = 0; i < n; i++) {
                    if (del[i]) continue;
                    if (uidl) sb_printf(&out, "%d %u.%u\r\n", i + 1, uv, uids[i]);
                    else sb_printf(&out, "%d %ld\r\n", i + 1, sizes[i]);
                }
                sb_puts(&out, ".\r\n");
                conn_printf(&c, "%s", out.data);
                sb_free(&out);
            }
        } else if (!strcasecmp(verb, "RETR")) {
            int k = msg_index(arg, n, del);
            size_t len;
            char *data, desc[400];
            sbuf out;
            if (k < 0 || !(data = store_read(user, "INBOX", uids[k], &len))) {
                conn_printf(&c, "-ERR No such message\r\n");
                continue;
            }
            conn_printf(&c, "+OK %zu octets\r\n", len);
            sb_init(&out);
            dot_stuff(&out, data, len); /* a line starting with "." gets a second "." */
            sb_puts(&out, ".\r\n");
            conn_send(&c, out.data, out.len);
            conn_log(&c, 1, "<message data> .");
            describe_message(data, len, desc, sizeof desc);
            log_line("[%s] Sent message %d to %s (RETR): %s", tag, k + 1, user, desc);
            sb_free(&out);
            free(data);
        } else if (!strcasecmp(verb, "DELE")) {
            int k = msg_index(arg, n, del);
            if (k < 0) conn_printf(&c, "-ERR No such message\r\n");
            else {
                del[k] = 1;
                conn_printf(&c, "+OK Message %d marked for deletion\r\n", k + 1);
            }
        } else if (!strcasecmp(verb, "RSET")) {
            for (i = 0; i < n; i++) del[i] = 0;
            conn_printf(&c, "+OK\r\n");
        } else if (!strcasecmp(verb, "NOOP")) {
            conn_printf(&c, "+OK\r\n");
        } else {
            conn_printf(&c, "-ERR Unknown command\r\n");
        }
    }

    if (!clean) {
        int marked = 0;
        for (i = 0; i < n; i++) marked += del[i];
        if (marked) snprintf(extra, sizeof extra, " - %d message(s) marked with DELE were kept (no QUIT, RFC 1939)", marked);
        if (c.err == CONN_STOPPED) conn_printf(&c, "-ERR Server is shutting down; no messages were deleted\r\n");
        else if (c.err == CONN_TIMEOUT) conn_printf(&c, "-ERR Idle timeout; no messages were deleted\r\n");
        else if (c.err == CONN_TOOLONG) conn_printf(&c, "-ERR Line too long\r\n");
    }
    if (lockfd >= 0) {
        flock(lockfd, LOCK_UN);
        close(lockfd);
    }
    log_disconnect(tag, clean, c.err, extra);
    free(uids);
    free(sizes);
    free(del);
    sb_free(&line);
}
