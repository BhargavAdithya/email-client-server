/*
 * IMAP4rev1 server (RFC 3501 subset): the "server copy" of the mailbox.
 *
 * Supported: CAPABILITY NOOP LOGOUT LOGIN LIST LSUB STATUS SELECT EXAMINE
 *            APPEND FETCH STORE SEARCH COPY MOVE EXPUNGE CLOSE
 *            (and UID FETCH/STORE/SEARCH/COPY/MOVE/EXPUNGE)
 * Extensions: UIDPLUS (RFC 4315: APPENDUID, COPYUID, UID EXPUNGE),
 *             MOVE (RFC 6851), SPECIAL-USE (RFC 6154: \Sent \Drafts \Trash)
 * FETCH items: UID FLAGS RFC822.SIZE BODY[HEADER] BODY.PEEK[HEADER]
 *              RFC822.HEADER BODY[] BODY.PEEK[] RFC822
 * Folders: INBOX, Sent, Drafts, Trash.
 *
 * Every client that logs in to the same account sees this one copy of the
 * mailbox, which is what keeps several devices in sync.
 *
 * Non-standard additions (the "X" prefix is how IMAP marks private extensions):
 *   XREGISTER address password name   create an account (sign-up)
 *   XCHECK address                    is this address still free?
 *   XWHOAMI                           address and display name of the signed-in user
 * A real provider does sign-up on a web page instead; these keep the demo
 * self-contained.
 */
#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#define MAX_APPEND (30 * 1024 * 1024)
#define CAPS "IMAP4rev1 LITERAL+ UIDPLUS MOVE SPECIAL-USE XREGISTER XCHECK XWHOAMI"

typedef struct {
    conn_t c;
    char user[64];
    int authed, selected, readonly;
    char folder[16];
    unsigned *uids;
    int n;
    char did[200];   /* commands used in this session, for the disconnect log line */
} imap_t;

static void reload(imap_t *s) {
    free(s->uids);
    s->uids = NULL;
    s->n = store_list(s->user, s->folder, &s->uids);
}

/* Read an atom or "quoted string" argument. */
static int get_astring(char **pp, char *out, size_t max) {
    char *p = *pp;
    size_t o = 0;
    while (*p == ' ') p++;
    if (*p == '"') {
        p++;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) p++;
            if (o + 1 < max) out[o++] = *p;
            p++;
        }
        if (*p != '"') return 0;
        p++;
    } else {
        if (!*p) return 0;
        while (*p && *p != ' ') {
            if (o + 1 < max) out[o++] = *p;
            p++;
        }
    }
    out[o] = '\0';
    *pp = p;
    return 1;
}

static void upper(char *s) {
    for (; *s; s++) *s = (char)toupper((unsigned char)*s);
}

/* Is v in a sequence set like "1:*", "4", "2,5:7"? */
static int in_set(const char *set, unsigned v, unsigned maxv) {
    const char *p = set;
    while (*p) {
        unsigned a, b;
        char *e;
        if (*p == '*') {
            a = maxv;
            p++;
        } else {
            a = (unsigned)strtoul(p, &e, 10);
            if (e == p) return 0;
            p = e;
        }
        b = a;
        if (*p == ':') {
            p++;
            if (*p == '*') {
                b = maxv;
                p++;
            } else {
                b = (unsigned)strtoul(p, &e, 10);
                if (e == p) return 0;
                p = e;
            }
        }
        if (a > b) {
            unsigned t = a;
            a = b;
            b = t;
        }
        if (v >= a && v <= b) return 1;
        if (*p == ',') p++;
        else break;
    }
    return 0;
}

/* Is tok present as a whole word in the (uppercased) FETCH item list? */
static int has_token(const char *items, const char *tok) {
    size_t tl = strlen(tok);
    const char *p = items;
    while ((p = strstr(p, tok)) != NULL) {
        char before = p == items ? ' ' : p[-1], after = p[tl];
        if ((before == ' ' || before == '(') && (after == ' ' || after == ')' || after == '\0')) return 1;
        p += tl;
    }
    return 0;
}

static size_t header_len(const char *d, size_t n) {
    const char *p = memmem(d, n, "\r\n\r\n", 4);
    if (p) return (size_t)(p - d) + 4;
    p = memmem(d, n, "\n\n", 2);
    if (p) return (size_t)(p - d) + 2;
    return n;
}

/* Append a FETCH item to both the wire response and the log summary. */
static void add_item(sbuf *out, sbuf *sum, int *first, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static void add_item(sbuf *out, sbuf *sum, int *first, const char *fmt, ...) {
    sbuf t;
    va_list ap;
    sb_init(&t);
    va_start(ap, fmt);
    sb_vprintf(&t, fmt, ap);
    va_end(ap);
    if (!*first) {
        sb_puts(out, " ");
        sb_puts(sum, " ");
    }
    *first = 0;
    sb_puts(out, t.data);
    sb_puts(sum, t.data);
    sb_free(&t);
}

static void fetch_one(imap_t *s, int i, const char *it, int uidcmd) {
    unsigned uid = s->uids[i];
    int want_uid = uidcmd || has_token(it, "UID");
    int want_flags = has_token(it, "FLAGS");
    int want_size = has_token(it, "RFC822.SIZE");
    int want_hdr = strstr(it, "BODY[HEADER]") || strstr(it, "BODY.PEEK[HEADER]") || has_token(it, "RFC822.HEADER");
    int full_peek = strstr(it, "BODY.PEEK[]") != NULL;
    int full_seen = strstr(it, "BODY[]") != NULL || has_token(it, "RFC822");
    char *data = NULL;
    size_t len = 0;
    int fl, first = 1;
    sbuf out, sum;

    if (want_hdr || full_peek || full_seen) {
        data = store_read(s->user, s->folder, uid, &len);
        if (!data) return;
    }
    fl = store_get_flags(s->user, s->folder, uid);
    if (full_seen && !(fl & F_SEEN) && !s->readonly) { /* reading sets \Seen */
        fl |= F_SEEN;
        store_set_flags(s->user, s->folder, uid, fl);
        want_flags = 1;
        log_line("[%s] %s opened message UID %u in %s (now marked read)", s->c.tag, s->user, uid, s->folder);
    }

    sb_init(&out);
    sb_init(&sum);
    sb_printf(&out, "* %d FETCH (", i + 1);
    sb_printf(&sum, "* %d FETCH (", i + 1);
    if (want_uid) add_item(&out, &sum, &first, "UID %u", uid);
    if (want_flags) {
        char fs[160];
        flags_str(fl, fs, sizeof fs);
        add_item(&out, &sum, &first, "FLAGS (%s)", fs);
    }
    if (want_size) add_item(&out, &sum, &first, "RFC822.SIZE %ld", store_size(s->user, s->folder, uid));
    if (want_hdr) {
        size_t hl = header_len(data, len);
        add_item(&out, &sum, &first, "%s {%zu}", strstr(it, "[HEADER]") ? "BODY[HEADER]" : "RFC822.HEADER", hl);
        sb_puts(&out, "\r\n");
        sb_append(&out, data, hl);
        sb_printf(&sum, " <%zu bytes of headers>", hl);
    }
    if (full_peek || full_seen) {
        add_item(&out, &sum, &first, "%s {%zu}", (full_peek || strstr(it, "BODY[]")) ? "BODY[]" : "RFC822", len);
        sb_puts(&out, "\r\n");
        sb_append(&out, data, len);
        sb_printf(&sum, " <%zu bytes of message>", len);
    }
    sb_puts(&out, ")\r\n");
    sb_puts(&sum, ")");
    conn_send(&s->c, out.data, out.len);
    conn_log(&s->c, 1, sum.data);
    sb_free(&out);
    sb_free(&sum);
    free(data);
}

static void cmd_login(imap_t *s, const char *tag, char *p) {
    char login[300], pw[128], u[64];
    if (!get_astring(&p, login, sizeof login) || !get_astring(&p, pw, sizeof pw)) {
        conn_printf(&s->c, "%s BAD Syntax: LOGIN user password\r\n", tag);
        return;
    }
    if (account_check(login, pw, u, sizeof u)) {
        snprintf(s->user, sizeof s->user, "%s", u);
        s->authed = 1;
        s->selected = 0;
        log_line("[%s] User %s@%s authenticated", s->c.tag, u, g_domain);
        conn_printf(&s->c, "%s OK LOGIN completed\r\n", tag);
    } else {
        log_line("[%s] Authentication failed for '%s'", s->c.tag, login);
        auth_failed_delay();
        conn_printf(&s->c, "%s NO [AUTHENTICATIONFAILED] Invalid username or password\r\n", tag);
    }
}

/* XREGISTER "alice@inlook.test" "password" "Alice Smith" */
static void cmd_register(imap_t *s, const char *tag, char *p) {
    char login[300], pw[128], name[128] = "", u[64];
    const char *why = "Invalid password";
    int r;
    if (!get_astring(&p, login, sizeof login) || !get_astring(&p, pw, sizeof pw)) {
        conn_printf(&s->c, "%s BAD Syntax: XREGISTER address password name\r\n", tag);
        return;
    }
    if (!get_astring(&p, name, sizeof name)) name[0] = '\0';
    if (!account_user(login, u, sizeof u)) {
        conn_printf(&s->c, "%s NO [CANNOT] Invalid address: use name@%s\r\n", tag, g_domain);
        return;
    }
    if (!name[0]) snprintf(name, sizeof name, "%s", u);
    if (!valid_password(pw, &why) || !valid_display_name(name, &why)) {
        conn_printf(&s->c, "%s NO [CANNOT] %s\r\n", tag, why);
        return;
    }
    r = account_add(u, pw, name);
    if (r == 0) {
        log_line("[%s] New account created: %s@%s (%s)", s->c.tag, u, g_domain, name);
        conn_printf(&s->c, "%s OK XREGISTER completed, account created\r\n", tag);
    } else if (r == 1) {
        conn_printf(&s->c, "%s NO [ALREADYEXISTS] That address is already registered\r\n", tag);
    } else if (r == 2) {
        conn_printf(&s->c, "%s NO [CANNOT] Invalid address, password or name\r\n", tag);
    } else {
        log_error("[%s] Could not save the new account %s", s->c.tag, u);
        conn_printf(&s->c, "%s NO [SERVERBUG] Could not save account\r\n", tag);
    }
}

/* XCHECK "alice@inlook.test" - lets the sign-up form say at once whether an
 * address is free, before the user chooses a password. */
static void cmd_check(imap_t *s, const char *tag, char *p) {
    char login[300], u[64];
    if (!get_astring(&p, login, sizeof login)) conn_printf(&s->c, "%s BAD Syntax: XCHECK address\r\n", tag);
    else if (!account_user(login, u, sizeof u)) conn_printf(&s->c, "%s NO [CANNOT] Invalid address: use name@%s\r\n", tag, g_domain);
    else if (account_exists(u)) conn_printf(&s->c, "%s NO [ALREADYEXISTS] That address is already registered\r\n", tag);
    else conn_printf(&s->c, "%s OK Address is available\r\n", tag);
}

static void cmd_whoami(imap_t *s, const char *tag) {
    char name[128];
    sbuf b;
    account_name(s->user, name, sizeof name);
    sb_init(&b);
    sb_printf(&b, "* XWHOAMI \"%s@%s\" \"", s->user, g_domain);
    sb_puts(&b, name); /* names never contain quotes or backslashes (validate.c) */
    sb_puts(&b, "\"\r\n");
    conn_printf(&s->c, "%s%s OK XWHOAMI completed\r\n", b.data, tag);
    sb_free(&b);
}

static int pat_match(const char *pat, const char *name) {
    return !strcmp(pat, "*") || !strcmp(pat, "%") || !strcasecmp(pat, name);
}

static void cmd_list(imap_t *s, const char *tag, const char *cmd, char *p) {
    char ref[256], pat[256];
    if (!get_astring(&p, ref, sizeof ref) || !get_astring(&p, pat, sizeof pat)) {
        conn_printf(&s->c, "%s BAD Syntax: %s reference mailbox\r\n", tag, cmd);
        return;
    }
    if (!pat[0]) conn_printf(&s->c, "* %s (\\Noselect) \"/\" \"\"\r\n", cmd);
    if (pat_match(pat, "INBOX")) conn_printf(&s->c, "* %s (\\HasNoChildren) \"/\" INBOX\r\n", cmd);
    if (pat_match(pat, "Sent")) conn_printf(&s->c, "* %s (\\HasNoChildren \\Sent) \"/\" Sent\r\n", cmd);
    if (pat_match(pat, "Drafts")) conn_printf(&s->c, "* %s (\\HasNoChildren \\Drafts) \"/\" Drafts\r\n", cmd);
    if (pat_match(pat, "Trash")) conn_printf(&s->c, "* %s (\\HasNoChildren \\Trash) \"/\" Trash\r\n", cmd);
    conn_printf(&s->c, "%s OK %s completed\r\n", tag, cmd);
}

static void cmd_select(imap_t *s, const char *tag, const char *cmd, char *p) {
    char name[64];
    const char *f;
    if (!get_astring(&p, name, sizeof name)) {
        conn_printf(&s->c, "%s BAD Syntax: %s mailbox\r\n", tag, cmd);
        return;
    }
    s->selected = 0;
    f = folder_canon(name);
    if (!f) {
        conn_printf(&s->c, "%s NO [NONEXISTENT] Mailbox does not exist\r\n", tag);
        return;
    }
    snprintf(s->folder, sizeof s->folder, "%s", f);
    s->selected = 1;
    s->readonly = !strcmp(cmd, "EXAMINE");
    reload(s);
    conn_printf(&s->c,
                "* FLAGS (" FLAG_LIST ")\r\n"
                "* OK [PERMANENTFLAGS (" FLAG_LIST ")] Flags permitted\r\n"
                "* %d EXISTS\r\n* 0 RECENT\r\n"
                "* OK [UIDVALIDITY %u] UIDs valid\r\n"
                "* OK [UIDNEXT %u] Predicted next UID\r\n"
                "%s OK [%s] %s completed\r\n",
                s->n, store_uidvalidity(s->user, f), store_uidnext(s->user, f),
                tag, s->readonly ? "READ-ONLY" : "READ-WRITE", cmd);
}

/* APPEND mailbox [(flags)] ["date"] {n} - returns -1 if the connection broke. */
static int cmd_append(imap_t *s, const char *tag, char *p, sbuf *line) {
    char name[64], *e, *buf, msg[64];
    const char *f;
    int fl = 0, plus = 0;
    unsigned long n;
    unsigned uid;
    if (!get_astring(&p, name, sizeof name)) {
        conn_printf(&s->c, "%s BAD Syntax: APPEND mailbox {size}\r\n", tag);
        return 0;
    }
    while (*p == ' ') p++;
    if (*p == '(') {
        char *close = strchr(p, ')');
        if (!close) {
            conn_printf(&s->c, "%s BAD Unterminated flag list\r\n", tag);
            return 0;
        }
        *close = '\0';
        fl = flags_parse(p);
        p = close + 1;
        while (*p == ' ') p++;
    }
    if (*p == '"') { /* optional date-time: ignored */
        char *q = strchr(p + 1, '"');
        if (q) p = q + 1;
        while (*p == ' ') p++;
    }
    if (*p != '{') {
        conn_printf(&s->c, "%s BAD Missing message literal\r\n", tag);
        return 0;
    }
    n = strtoul(p + 1, &e, 10);
    if (*e == '+') {
        plus = 1;
        e++;
    }
    if (*e != '}') {
        conn_printf(&s->c, "%s BAD Bad literal\r\n", tag);
        return 0;
    }
    if (n > MAX_APPEND) {
        conn_printf(&s->c, "%s NO [TOOBIG] Message too large\r\n", tag);
        return plus ? -1 : 0;
    }
    if (!plus) conn_printf(&s->c, "+ Ready for literal data\r\n");
    buf = malloc(n + 1);
    if (!buf || conn_read_exact(&s->c, buf, n) < 0) {
        free(buf);
        return -1;
    }
    snprintf(msg, sizeof msg, "<literal: %lu bytes>", n);
    conn_log(&s->c, 0, msg);
    if (conn_getline(&s->c, line) < 0) { /* end of the APPEND command line */
        free(buf);
        return -1;
    }
    f = folder_canon(name);
    if (!f) conn_printf(&s->c, "%s NO [TRYCREATE] Mailbox does not exist\r\n", tag);
    else if (store_add(s->user, f, buf, n, fl, &uid) != 0) conn_printf(&s->c, "%s NO Could not store message\r\n", tag);
    else {
        char desc[400];
        describe_message(buf, n, desc, sizeof desc);
        log_line("[%s] Stored a message in %s's %s folder (UID %u, %s)", s->c.tag, s->user, f, uid, desc);
        conn_printf(&s->c, "%s OK [APPENDUID %u %u] APPEND completed\r\n", tag, store_uidvalidity(s->user, f), uid);
        if (s->selected && !strcmp(s->folder, f)) reload(s);
    }
    free(buf);
    return 0;
}

static void cmd_fetch(imap_t *s, const char *tag, char *p, int uid) {
    char set[512], items[512];
    unsigned maxv = uid ? (s->n ? s->uids[s->n - 1] : 0) : (unsigned)s->n;
    int i;
    if (!get_astring(&p, set, sizeof set) || !*p) {
        conn_printf(&s->c, "%s BAD Syntax: FETCH set items\r\n", tag);
        return;
    }
    snprintf(items, sizeof items, "%s", p);
    upper(items);
    for (i = 0; i < s->n; i++) {
        unsigned v = uid ? s->uids[i] : (unsigned)(i + 1);
        if (in_set(set, v, maxv)) fetch_one(s, i, items, uid);
    }
    conn_printf(&s->c, "%s OK %sFETCH completed\r\n", tag, uid ? "UID " : "");
}

static void cmd_store(imap_t *s, const char *tag, char *p, int uid) {
    char set[512], act[32];
    unsigned maxv = uid ? (s->n ? s->uids[s->n - 1] : 0) : (unsigned)s->n;
    int fl = 0, mode, silent, i;
    if (!get_astring(&p, set, sizeof set) || !get_astring(&p, act, sizeof act)) {
        conn_printf(&s->c, "%s BAD Syntax: STORE set +FLAGS (flags)\r\n", tag);
        return;
    }
    upper(act);
    mode = act[0] == '+' ? 1 : act[0] == '-' ? -1 : 0;
    silent = strstr(act, ".SILENT") != NULL;
    if (strncmp(act + (mode ? 1 : 0), "FLAGS", 5) != 0) {
        conn_printf(&s->c, "%s BAD Unknown STORE item\r\n", tag);
        return;
    }
    if (s->readonly) {
        conn_printf(&s->c, "%s NO Mailbox is read-only\r\n", tag);
        return;
    }
    fl = flags_parse(p);
    {
        char fs[160];
        flags_str(fl, fs, sizeof fs);
        log_line("[%s] %s changed flags in %s: %s%s on %s", s->c.tag, s->user, s->folder, mode == 1 ? "+" : mode == -1 ? "-" : "=",
                 fs[0] ? fs : "(none)", set);
    }
    for (i = 0; i < s->n; i++) {
        unsigned v = uid ? s->uids[i] : (unsigned)(i + 1);
        int cur, nw;
        char fs[160];
        if (!in_set(set, v, maxv)) continue;
        cur = store_get_flags(s->user, s->folder, s->uids[i]);
        nw = mode == 1 ? (cur | fl) : mode == -1 ? (cur & ~fl) : fl;
        store_set_flags(s->user, s->folder, s->uids[i], nw);
        if (!silent) {
            flags_str(nw, fs, sizeof fs);
            if (uid) conn_printf(&s->c, "* %d FETCH (UID %u FLAGS (%s))\r\n", i + 1, s->uids[i], fs);
            else conn_printf(&s->c, "* %d FETCH (FLAGS (%s))\r\n", i + 1, fs);
        }
    }
    conn_printf(&s->c, "%s OK %sSTORE completed\r\n", tag, uid ? "UID " : "");
}

static void cmd_search(imap_t *s, const char *tag, char *p, int uid) {
    char crit[256];
    int unseen, seen, deleted, i;
    sbuf out;
    snprintf(crit, sizeof crit, " %s ", p);
    upper(crit);
    unseen = strstr(crit, " UNSEEN ") != NULL;
    seen = strstr(crit, " SEEN ") != NULL;
    deleted = strstr(crit, " DELETED ") != NULL;
    sb_init(&out);
    sb_puts(&out, "* SEARCH");
    for (i = 0; i < s->n; i++) {
        int fl = store_get_flags(s->user, s->folder, s->uids[i]);
        if (unseen && (fl & F_SEEN)) continue;
        if (seen && !(fl & F_SEEN)) continue;
        if (deleted && !(fl & F_DELETED)) continue;
        if (uid) sb_printf(&out, " %u", s->uids[i]);
        else sb_printf(&out, " %d", i + 1);
    }
    sb_puts(&out, "\r\n");
    conn_printf(&s->c, "%s", out.data);
    conn_printf(&s->c, "%s OK %sSEARCH completed\r\n", tag, uid ? "UID " : "");
    sb_free(&out);
}

/* EXPUNGE permanently removes every \Deleted message; "UID EXPUNGE set"
 * (UIDPLUS) only those in the set, so other clients' marks are left alone. */
static void cmd_expunge(imap_t *s, const char *tag, int silent, const char *uidset) {
    unsigned maxv = s->n ? s->uids[s->n - 1] : 0;
    int i;
    sbuf out;
    if (s->readonly) {
        if (tag) conn_printf(&s->c, "%s NO Mailbox is read-only\r\n", tag);
        return;
    }
    sb_init(&out);
    for (i = s->n - 1; i >= 0; i--) { /* highest first so sequence numbers stay valid */
        if (uidset && !in_set(uidset, s->uids[i], maxv)) continue;
        if (store_get_flags(s->user, s->folder, s->uids[i]) & F_DELETED) {
            store_delete(s->user, s->folder, s->uids[i]);
            sb_printf(&out, "* %d EXPUNGE\r\n", i + 1);
        }
    }
    reload(s);
    if (out.len) {
        int k = 0;
        const char *q;
        for (q = out.data; (q = strstr(q, "EXPUNGE")) != NULL; q++) k++;
        log_line("[%s] Permanently deleted %d message(s) from %s's %s folder (files removed from disk)", s->c.tag, k,
                 s->user, s->folder);
    }
    if (!silent && out.len) conn_printf(&s->c, "%s", out.data);
    if (tag) conn_printf(&s->c, "%s OK %sEXPUNGE completed\r\n", tag, uidset ? "UID " : "");
    sb_free(&out);
}

/* COPY / MOVE set mailbox. The reply carries [COPYUID validity old new]
 * (UIDPLUS) so the client knows the message's UID in the target folder. */
static void cmd_copy(imap_t *s, const char *tag, char *p, int uid, int move) {
    char set[512], name[64];
    const char *cmd = move ? "MOVE" : "COPY", *dst;
    unsigned maxv = uid ? (s->n ? s->uids[s->n - 1] : 0) : (unsigned)s->n;
    int i, *hit, nhit = 0, fail = 0;
    sbuf olds, news, out;
    if (!get_astring(&p, set, sizeof set) || !get_astring(&p, name, sizeof name)) {
        conn_printf(&s->c, "%s BAD Syntax: %s set mailbox\r\n", tag, cmd);
        return;
    }
    if (!(dst = folder_canon(name))) {
        conn_printf(&s->c, "%s NO [TRYCREATE] Mailbox does not exist\r\n", tag);
        return;
    }
    if (move && (s->readonly || !strcmp(dst, s->folder))) {
        conn_printf(&s->c, "%s NO Cannot move messages there\r\n", tag);
        return;
    }
    hit = calloc((size_t)s->n + 1, sizeof *hit);
    if (!hit) {
        conn_printf(&s->c, "%s NO [SERVERBUG] Out of memory\r\n", tag);
        return;
    }
    sb_init(&olds);
    sb_init(&news);
    sb_init(&out);
    for (i = 0; i < s->n; i++) {
        unsigned v = uid ? s->uids[i] : (unsigned)(i + 1), nu;
        if (!in_set(set, v, maxv)) continue;
        if (store_copy(s->user, s->folder, s->uids[i], dst, &nu) != 0) {
            fail = 1;
            break;
        }
        sb_printf(&olds, "%s%u", olds.len ? "," : "", s->uids[i]);
        sb_printf(&news, "%s%u", news.len ? "," : "", nu);
        hit[i] = 1;
        nhit++;
    }
    if (nhit && !fail)
        log_line("[%s] %s %s %d message(s) from %s to %s", s->c.tag, s->user, move ? "moved" : "copied", nhit, s->folder, dst);
    if (fail) {
        log_error("[%s] Could not %s messages of %s from %s to %s", s->c.tag, move ? "move" : "copy", s->user, s->folder, dst);
        conn_printf(&s->c, "%s NO Could not %s all messages\r\n", tag, move ? "move" : "copy");
    } else if (!nhit) {
        conn_printf(&s->c, "%s OK %s%s completed, no messages matched\r\n", tag, uid ? "UID " : "", cmd);
    } else if (!move) {
        conn_printf(&s->c, "%s OK [COPYUID %u %s %s] %s%s completed\r\n", tag, store_uidvalidity(s->user, dst),
                    olds.data, news.data, uid ? "UID " : "", cmd);
    } else { /* MOVE = copy, then expunge the originals */
        conn_printf(&s->c, "* OK [COPYUID %u %s %s] Moved\r\n", store_uidvalidity(s->user, dst), olds.data, news.data);
        for (i = s->n - 1; i >= 0; i--)
            if (hit[i]) {
                store_delete(s->user, s->folder, s->uids[i]);
                sb_printf(&out, "* %d EXPUNGE\r\n", i + 1);
            }
        reload(s);
        conn_printf(&s->c, "%s%s OK %s%s completed\r\n", out.data, tag, uid ? "UID " : "", cmd);
    }
    free(hit);
    sb_free(&olds);
    sb_free(&news);
    sb_free(&out);
}

/* STATUS mailbox (MESSAGES UNSEEN UIDNEXT UIDVALIDITY RECENT): counters
 * without selecting the folder - used for unread counts and new-mail checks. */
static void cmd_status(imap_t *s, const char *tag, char *p) {
    char name[64], items[256];
    const char *f;
    unsigned *uids;
    int n, i, unseen = 0, first = 1;
    sbuf out;
    if (!get_astring(&p, name, sizeof name) || !*p) {
        conn_printf(&s->c, "%s BAD Syntax: STATUS mailbox (items)\r\n", tag);
        return;
    }
    if (!(f = folder_canon(name))) {
        conn_printf(&s->c, "%s NO [NONEXISTENT] Mailbox does not exist\r\n", tag);
        return;
    }
    snprintf(items, sizeof items, " %s ", p);
    upper(items);
    for (i = 0; items[i]; i++)
        if (items[i] == '(' || items[i] == ')') items[i] = ' ';
    n = store_list(s->user, f, &uids);
    for (i = 0; i < n; i++)
        if (!(store_get_flags(s->user, f, uids[i]) & F_SEEN)) unseen++;
    free(uids);
    sb_init(&out);
    sb_printf(&out, "* STATUS %s (", f);
#define ITEM(k, fmt, v)                                                    \
    if (strstr(items, " " k " ")) {                                       \
        sb_printf(&out, "%s" k " " fmt, first ? "" : " ", v);              \
        first = 0;                                                         \
    }
    ITEM("MESSAGES", "%d", n)
    ITEM("RECENT", "%d", 0)
    ITEM("UNSEEN", "%d", unseen)
    ITEM("UIDNEXT", "%u", store_uidnext(s->user, f))
    ITEM("UIDVALIDITY", "%u", store_uidvalidity(s->user, f))
#undef ITEM
    conn_printf(&s->c, "%s)\r\n%s OK STATUS completed\r\n", out.data, tag);
    sb_free(&out);
}

void handle_imap(int fd, const char *peer) {
    imap_t s;
    sbuf line;
    char tagbuf[96];
    int clean = 0;

    memset(&s, 0, sizeof s);
    snprintf(tagbuf, sizeof tagbuf, "IMAP %s", peer);
    conn_init(&s.c, fd, tagbuf, 1);
    sb_init(&line);
    log_line("[%s] Client connected", tagbuf);
    conn_printf(&s.c, "* OK [CAPABILITY " CAPS "] %s Inlook IMAP4rev1 server ready\r\n", g_domain);

    while (conn_next_command(&s.c, &line, IDLE_TIMEOUT) >= 0) {
        char tag[64], cmd[32], *p = line.data;
        int uid = 0;
        if (!get_astring(&p, tag, sizeof tag) || !tag[0]) {
            conn_printf(&s.c, "* BAD Empty command line\r\n");
            continue;
        }
        if (!get_astring(&p, cmd, sizeof cmd)) {
            conn_printf(&s.c, "%s BAD Missing command\r\n", tag);
            continue;
        }
        upper(cmd);
        if (!strcmp(cmd, "UID")) {
            uid = 1;
            if (!get_astring(&p, cmd, sizeof cmd)) {
                conn_printf(&s.c, "%s BAD Missing UID command\r\n", tag);
                continue;
            }
            upper(cmd);
        }
        while (*p == ' ') p++;
        if (strlen(s.did) + strlen(cmd) + 6 < sizeof s.did && !strstr(s.did, cmd)) /* remember each command once */
            snprintf(s.did + strlen(s.did), sizeof s.did - strlen(s.did), "%s%s%s", s.did[0] ? " " : "", uid ? "UID " : "", cmd);

        if (!strcmp(cmd, "CAPABILITY"))
            conn_printf(&s.c, "* CAPABILITY " CAPS "\r\n%s OK CAPABILITY completed\r\n", tag);
        else if (!strcmp(cmd, "NOOP"))
            conn_printf(&s.c, "%s OK NOOP completed\r\n", tag);
        else if (!strcmp(cmd, "LOGOUT")) {
            conn_printf(&s.c, "* BYE Inlook IMAP server logging out\r\n%s OK LOGOUT completed\r\n", tag);
            clean = 1;
            break;
        } else if (!strcmp(cmd, "LOGIN")) cmd_login(&s, tag, p);
        else if (!strcmp(cmd, "XREGISTER")) cmd_register(&s, tag, p);
        else if (!strcmp(cmd, "XCHECK")) cmd_check(&s, tag, p);
        else if (!s.authed) conn_printf(&s.c, "%s NO Please LOGIN first\r\n", tag);
        else if (!strcmp(cmd, "XWHOAMI")) cmd_whoami(&s, tag);
        else if (!strcmp(cmd, "LIST") || !strcmp(cmd, "LSUB")) cmd_list(&s, tag, cmd, p);
        else if (!strcmp(cmd, "SELECT") || !strcmp(cmd, "EXAMINE")) cmd_select(&s, tag, cmd, p);
        else if (!strcmp(cmd, "STATUS")) cmd_status(&s, tag, p);
        else if (!strcmp(cmd, "APPEND")) {
            if (cmd_append(&s, tag, p, &line) < 0) break;
        } else if (!s.selected) conn_printf(&s.c, "%s BAD No mailbox selected\r\n", tag);
        else if (!strcmp(cmd, "FETCH")) cmd_fetch(&s, tag, p, uid);
        else if (!strcmp(cmd, "STORE")) cmd_store(&s, tag, p, uid);
        else if (!strcmp(cmd, "SEARCH")) cmd_search(&s, tag, p, uid);
        else if (!strcmp(cmd, "COPY")) cmd_copy(&s, tag, p, uid, 0);
        else if (!strcmp(cmd, "MOVE")) cmd_copy(&s, tag, p, uid, 1);
        else if (!strcmp(cmd, "EXPUNGE")) {
            if (uid && !*p) conn_printf(&s.c, "%s BAD Syntax: UID EXPUNGE set\r\n", tag);
            else cmd_expunge(&s, tag, 0, uid ? p : NULL);
        } else if (!strcmp(cmd, "CLOSE")) {
            cmd_expunge(&s, NULL, 1, NULL);
            s.selected = 0;
            conn_printf(&s.c, "%s OK CLOSE completed\r\n", tag);
        } else conn_printf(&s.c, "%s BAD Unknown command %s\r\n", tag, cmd);
    }
    /* RFC 3501 7.1.5: the server says BYE before it closes the connection */
    if (!clean) {
        if (s.c.err == CONN_STOPPED) conn_printf(&s.c, "* BYE Server is shutting down\r\n");
        else if (s.c.err == CONN_TIMEOUT) conn_printf(&s.c, "* BYE Autologout; idle for too long\r\n");
        else if (s.c.err == CONN_TOOLONG) conn_printf(&s.c, "* BYE Line too long\r\n");
    }
    {
        char extra[260];
        snprintf(extra, sizeof extra, " (commands used: %s)", s.did[0] ? s.did : "none");
        log_disconnect(tagbuf, clean, s.c.err, extra);
    }
    free(s.uids);
    sb_free(&line);
}
