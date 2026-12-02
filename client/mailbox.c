/*
 * Mailbox operations. Every action is a real protocol exchange with the
 * mail server - the client keeps no mailbox state of its own, so any number
 * of clients logged in to the same account always show the same mailbox:
 *
 *   login / list / read / read-unread / counts     -> IMAP  LOGIN, SELECT, FETCH, STORE, STATUS
 *   delete (to Trash) / restore                    -> IMAP  UID MOVE (+ $FromSent/$FromDrafts keyword)
 *   delete permanently / empty Trash               -> IMAP  UID STORE \Deleted + UID EXPUNGE
 *   save draft                                     -> IMAP  APPEND Drafts (\Draft), old copy expunged
 *   (server unreachable)                           -> the draft is written to localmail/<user>/unsent-*.eml
 *   send                                           -> SMTP, then IMAP APPEND Sent, draft removed,
 *                                                     original marked \Answered
 *   download                                       -> POP3 (local copy, see proto.c)
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <unistd.h>

/* ---------- helpers ---------- */

void local_dir(const char *user, char *out, size_t n) { snprintf(out, n, "%s/%s", g_localdir, user); }

static int is_imap_folder(const char *f) {
    return f && (!strcmp(f, FOLDER_INBOX) || !strcmp(f, FOLDER_SENT) || !strcmp(f, FOLDER_DRAFTS) ||
                 !strcmp(f, FOLDER_TRASH));
}
static int is_local_folder(const char *f) { return f && !strcmp(f, FOLDER_LOCAL); }

/* A UID ("42") */
static int valid_uid(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    for (; s[n]; n++)
        if (!isdigit((unsigned char)s[n])) return 0;
    return n > 0 && n < 11;
}

/* A UID set ("3,7,9" / "1:*") */
static int valid_uidset(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    for (; s[n]; n++)
        if (!isdigit((unsigned char)s[n]) && !strchr(",:*", s[n])) return 0;
    return n > 0 && n < 400;
}

static int valid_local_id(const char *s) {
    size_t n = 0;
    if (!s || s[0] == '.') return 0;
    for (; s[n]; n++)
        if (!(isalnum((unsigned char)s[n]) || s[n] == '.' || s[n] == '_' || s[n] == '-')) return 0;
    return n > 0 && n < 100;
}

/* "[ALREADYEXISTS] text" -> "text" */
static const char *clean_err(const char *e) {
    if (*e == '[') {
        const char *p = strstr(e, "] ");
        if (p) return p + 2;
    }
    return e;
}

static int open_imap(imap_c *m, const creds_t *c, char *err, size_t en) {
    int rc;
    if (imap_connect(m, err, en) != 0) return -1;
    rc = imap_login(m, c->addr, c->pass, err, en);
    if (rc != 1) {
        imap_logout(m);
        if (rc == 0) snprintf(err, en, "The mail server rejected the login");
        return -1;
    }
    return 0;
}

static void cb_exists(void *ctx, const char *line, const char *lit, size_t ll) {
    int n;
    char word[16];
    (void)lit;
    (void)ll;
    if (sscanf(line, "* %d %15s", &n, word) == 2 && !strcmp(word, "EXISTS")) *(int *)ctx = n;
}

static int imap_select(imap_c *m, const char *folder, int *exists, char *err, size_t en) {
    int ex = 0, rc = imap_cmd(m, cb_exists, &ex, err, en, "SELECT %s", folder);
    if (exists) *exists = ex;
    return rc;
}

/* Find "KEY <number>" in an untagged response line. */
static long fetch_num(const char *line, const char *key) {
    size_t kl = strlen(key);
    const char *p = line;
    while ((p = strstr(p, key)) != NULL) {
        if (p > line && (p[-1] == ' ' || p[-1] == '(') && p[kl] == ' ') return strtol(p + kl + 1, NULL, 10);
        p += kl;
    }
    return -1;
}

/* Is `flag` inside the FLAGS (...) list of a FETCH response? */
static int has_flag(const char *line, const char *flag) {
    const char *p = strstr(line, "FLAGS ("), *e, *s;
    size_t fl = strlen(flag);
    if (!p) return 0;
    e = strchr(p, ')');
    for (s = p + 7; e && (s = strstr(s, flag)) != NULL && s < e; s += fl)
        if ((s[-1] == ' ' || s[-1] == '(') && (s[fl] == ' ' || s[fl] == ')')) return 1;
    return 0;
}

/* ---------- accounts ---------- */

static void cb_whoami(void *ctx, const char *line, const char *lit, size_t ll) {
    creds_t *c = ctx;
    const char *p;
    (void)lit;
    (void)ll;
    if (strncmp(line, "* XWHOAMI ", 10) != 0) return;
    p = strchr(line + 10, ' '); /* skip the quoted address */
    if (p && p[1] == '"') snprintf(c->name, sizeof c->name, "%.*s", (int)strcspn(p + 2, "\""), p + 2);
}

/* Sign in with the full address, then ask the server for the display name. */
int mb_login(creds_t *c, char *err, size_t en) {
    imap_c m;
    char dom[256];
    int rc;
    if (!split_email(c->addr, c->user, sizeof c->user, dom, sizeof dom)) {
        snprintf(err, en, "Invalid email address");
        return 0;
    }
    snprintf(c->addr, sizeof c->addr, "%.60s@%.60s", c->user, dom);
    if (imap_connect(&m, err, en) != 0) return -1;
    rc = imap_login(&m, c->addr, c->pass, err, en);
    if (rc == 1) {
        c->name[0] = '\0';
        if (imap_cmd(&m, cb_whoami, c, err, en, "XWHOAMI") < 0) rc = -1;
    }
    imap_logout(&m);
    if (rc == 0) snprintf(err, en, "Incorrect email address or password");
    if (rc == 1 && !c->name[0]) snprintf(c->name, sizeof c->name, "%s", c->user);
    return rc;
}

static int simple_cmd(const char *what, const char *a1, const char *a2, const char *a3, char *err, size_t en) {
    imap_c m;
    sbuf a;
    char e2[512] = "";
    int rc;
    if (imap_connect(&m, err, en) != 0) return -1;
    sb_init(&a);
    imap_quote(&a, a1);
    if (a2) {
        sb_puts(&a, " ");
        imap_quote(&a, a2);
    }
    if (a3) {
        sb_puts(&a, " ");
        imap_quote(&a, a3);
    }
    rc = imap_cmd(&m, NULL, NULL, e2, sizeof e2, "%s %s", what, a.data);
    sb_free(&a);
    imap_logout(&m);
    if (rc != 1) snprintf(err, en, "%s", clean_err(e2));
    return rc;
}

int mb_register(const char *addr, const char *pass, const char *name, char *err, size_t en) {
    return simple_cmd("XREGISTER", addr, pass, name, err, en);
}

int mb_check_address(const char *addr, char *err, size_t en) { return simple_cmd("XCHECK", addr, NULL, NULL, err, en); }

/* ---------- folder counters (IMAP STATUS) ---------- */

static void cb_status(void *ctx, const char *line, const char *lit, size_t ll) {
    mb_status_t *st = ctx;
    (void)lit;
    (void)ll;
    if (strncmp(line, "* STATUS ", 9) != 0) return;
    line += 9;
    if (!strncasecmp(line, "INBOX ", 6)) {
        st->inbox_total = fetch_num(line, "MESSAGES");
        st->inbox_unseen = fetch_num(line, "UNSEEN");
        st->inbox_uidnext = fetch_num(line, "UIDNEXT");
    } else if (!strncmp(line, "Drafts ", 7)) {
        st->drafts = fetch_num(line, "MESSAGES");
    } else if (!strncmp(line, "Trash ", 6)) {
        st->trash = fetch_num(line, "MESSAGES");
    }
}

int mb_status(const creds_t *c, mb_status_t *st, char *err, size_t en) {
    imap_c m;
    int ok;
    memset(st, 0, sizeof *st);
    if (open_imap(&m, c, err, en) != 0) return -1;
    ok = imap_cmd(&m, cb_status, st, err, en, "STATUS INBOX (MESSAGES UNSEEN UIDNEXT)") == 1 &&
         imap_cmd(&m, cb_status, st, err, en, "STATUS Drafts (MESSAGES)") == 1 &&
         imap_cmd(&m, cb_status, st, err, en, "STATUS Trash (MESSAGES)") == 1;
    imap_logout(&m);
    return ok ? 0 : -1;
}

/* ---------- listing ---------- */

typedef struct { summary_t *a; int n, cap; const char *folder; } list_ctx;

static summary_t *push(list_ctx *l) {
    if (l->n == l->cap) {
        summary_t *na;
        l->cap = l->cap ? l->cap * 2 : 16;
        na = realloc(l->a, (size_t)l->cap * sizeof *l->a);
        if (!na) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
        l->a = na;
    }
    memset(&l->a[l->n], 0, sizeof *l->a);
    return &l->a[l->n++];
}

static void fill(summary_t *s, const char *folder, const char *id, const char *hdr, size_t hl, long size) {
    char ct[256];
    snprintf(s->id, sizeof s->id, "%s", id);
    snprintf(s->folder, sizeof s->folder, "%s", folder);
    mime_header_decoded(hdr, hl, "From", s->from, sizeof s->from);
    mime_header_decoded(hdr, hl, "To", s->to, sizeof s->to);
    mime_header_decoded(hdr, hl, "Subject", s->subject, sizeof s->subject);
    mime_header(hdr, hl, "Date", s->date, sizeof s->date);
    mime_header(hdr, hl, "Message-ID", s->msgid, sizeof s->msgid);
    mime_header(hdr, hl, "In-Reply-To", s->in_reply_to, sizeof s->in_reply_to);
    mime_header(hdr, hl, "References", s->references, sizeof s->references);
    mime_header(hdr, hl, "Content-Type", ct, sizeof ct);
    s->when = mime_time(s->date);
    s->size = size;
    s->attach = !strncasecmp(ct, "multipart/mixed", 15);
}

static void cb_list(void *ctx, const char *line, const char *lit, size_t ll) {
    list_ctx *l = ctx;
    summary_t *s;
    long uid;
    char id[24];
    if (!lit || !strstr(line, " FETCH (")) return;
    uid = fetch_num(line, "UID");
    if (uid <= 0) return;
    snprintf(id, sizeof id, "%ld", uid);
    s = push(l);
    fill(s, l->folder, id, lit, ll, fetch_num(line, "RFC822.SIZE"));
    s->seen = has_flag(line, "\\Seen");
    s->answered = has_flag(line, "\\Answered");
    s->origin = has_flag(line, "$FromSent") ? ORIGIN_SENT : has_flag(line, "$FromDrafts") ? ORIGIN_DRAFTS : ORIGIN_INBOX;
}

static int cmp_newest_first(const void *a, const void *b) {
    const summary_t *x = a, *y = b;
    if (x->when != y->when) return x->when < y->when ? 1 : -1;
    return strverscmp(y->id, x->id);
}

int mb_list(const creds_t *c, const char *folder, summary_t **out, int *n, char *err, size_t en) {
    list_ctx l = {NULL, 0, 0, folder};
    *out = NULL;
    *n = 0;

    if (is_local_folder(folder)) {
        char dir[700];
        DIR *d;
        struct dirent *e;
        local_dir(c->user, dir, sizeof dir);
        if ((d = opendir(dir)) != NULL) {
            while ((e = readdir(d)) != NULL) {
                size_t nl = strlen(e->d_name), len;
                char path[1100], id[256], *data;
                summary_t *s;
                if (nl < 5 || strcmp(e->d_name + nl - 4, ".eml") != 0 || e->d_name[0] == '.') continue;
                snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
                if (!(data = read_file(path, &len))) continue;
                snprintf(id, sizeof id, "%.*s", (int)(nl - 4), e->d_name);
                s = push(&l);
                fill(s, folder, id, data, len, (long)len);
                s->seen = 1;
                s->unsent = !strncmp(id, "unsent-", 7);
                free(data);
            }
            closedir(d);
        }
    } else if (is_imap_folder(folder)) {
        imap_c m;
        int exists = 0;
        if (open_imap(&m, c, err, en) != 0) return -1;
        if (imap_select(&m, folder, &exists, err, en) != 1 ||
            (exists > 0 &&
             imap_cmd(&m, cb_list, &l, err, en, "UID FETCH 1:* (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER])") != 1)) {
            imap_logout(&m);
            free(l.a);
            return -1;
        }
        imap_logout(&m);
    } else {
        snprintf(err, en, "Unknown folder");
        return -1;
    }
    if (l.n) qsort(l.a, (size_t)l.n, sizeof *l.a, cmp_newest_first);
    *out = l.a;
    *n = l.n;
    return 0;
}

/* ---------- reading ---------- */

typedef struct { sbuf *data; int got; } body_ctx;

static void cb_body(void *ctx, const char *line, const char *lit, size_t ll) {
    body_ctx *bc = ctx;
    if (lit && !bc->got && strstr(line, " FETCH (")) {
        sb_append(bc->data, lit, ll);
        bc->got = 1;
    }
}

char *mb_load(const creds_t *c, const char *folder, const char *id, int peek, size_t *len, char *err, size_t en) {
    imap_c m;
    sbuf data;
    body_ctx bc;

    if (is_local_folder(folder)) {
        char path[1100], *d;
        if (!valid_local_id(id)) {
            snprintf(err, en, "Invalid message id");
            return NULL;
        }
        snprintf(path, sizeof path, "%s/%s/%s.eml", g_localdir, c->user, id);
        d = read_file(path, len);
        if (!d) snprintf(err, en, "This message is no longer on this computer");
        return d;
    }
    if (!is_imap_folder(folder) || !valid_uid(id)) {
        snprintf(err, en, "Invalid folder or message id");
        return NULL;
    }
    if (open_imap(&m, c, err, en) != 0) return NULL;
    sb_init(&data);
    bc.data = &data;
    bc.got = 0;
    /* BODY[] marks the message \Seen on the server; BODY.PEEK[] does not */
    if (imap_select(&m, folder, NULL, err, en) != 1 ||
        imap_cmd(&m, cb_body, &bc, err, en, "UID FETCH %s (UID FLAGS %s)", id, peek ? "BODY.PEEK[]" : "BODY[]") != 1) {
        imap_logout(&m);
        sb_free(&data);
        return NULL;
    }
    imap_logout(&m);
    if (!bc.got) {
        sb_free(&data);
        snprintf(err, en, "The message is no longer there (it may have been moved or deleted on another device)");
        return NULL;
    }
    *len = data.len;
    return data.data;
}

/* ---------- flags, Trash, restore, permanent delete ---------- */

int mb_set_seen(const creds_t *c, const char *folder, const char *id, int seen, char *err, size_t en) {
    imap_c m;
    int rc;
    if (!is_imap_folder(folder) || !valid_uidset(id)) {
        snprintf(err, en, "Read/unread exists only for mail on the server");
        return -1;
    }
    if (open_imap(&m, c, err, en) != 0) return -1;
    rc = imap_select(&m, folder, NULL, err, en) == 1 &&
         imap_cmd(&m, NULL, NULL, err, en, "UID STORE %s %sFLAGS.SILENT (\\Seen)", id, seen ? "+" : "-") == 1;
    imap_logout(&m);
    return rc ? 0 : -1;
}

/* Move to Trash. A keyword remembers the source folder, so Restore can put
 * it back (Inbox is the default and needs no keyword). */
int mb_trash(const creds_t *c, const char *folder, const char *id, char *err, size_t en) {
    imap_c m;
    const char *kw = !strcmp(folder, FOLDER_SENT) ? "$FromSent" : !strcmp(folder, FOLDER_DRAFTS) ? "$FromDrafts" : NULL;
    int rc;
    if (!is_imap_folder(folder) || !strcmp(folder, FOLDER_TRASH) || !valid_uidset(id)) {
        snprintf(err, en, "Invalid folder or message id");
        return -1;
    }
    if (open_imap(&m, c, err, en) != 0) return -1;
    rc = imap_select(&m, folder, NULL, err, en) == 1 &&
         imap_cmd(&m, NULL, NULL, err, en, "UID STORE %s -FLAGS.SILENT ($FromSent $FromDrafts)", id) == 1 &&
         (!kw || imap_cmd(&m, NULL, NULL, err, en, "UID STORE %s +FLAGS.SILENT (%s)", id, kw) == 1) &&
         imap_cmd(&m, NULL, NULL, err, en, "UID MOVE %s %s", id, FOLDER_TRASH) == 1;
    imap_logout(&m);
    return rc ? 0 : -1;
}

static void cb_flags(void *ctx, const char *line, const char *lit, size_t ll) {
    (void)lit;
    (void)ll;
    if (!strstr(line, " FETCH (")) return;
    *(int *)ctx = has_flag(line, "$FromSent") ? ORIGIN_SENT : has_flag(line, "$FromDrafts") ? ORIGIN_DRAFTS : ORIGIN_INBOX;
}

/* Move a message from Trash back to the folder it was deleted from. */
int mb_restore(const creds_t *c, const char *id, char *dest, size_t dn, char *err, size_t en) {
    imap_c m;
    int origin = -1, rc;
    const char *to;
    if (!valid_uid(id)) {
        snprintf(err, en, "Invalid message id");
        return -1;
    }
    if (open_imap(&m, c, err, en) != 0) return -1;
    rc = imap_select(&m, FOLDER_TRASH, NULL, err, en) == 1 &&
         imap_cmd(&m, cb_flags, &origin, err, en, "UID FETCH %s (FLAGS)", id) == 1;
    if (rc && origin < 0) {
        snprintf(err, en, "The message is no longer in Trash");
        rc = 0;
    }
    if (rc) {
        to = origin == ORIGIN_SENT ? FOLDER_SENT : origin == ORIGIN_DRAFTS ? FOLDER_DRAFTS : FOLDER_INBOX;
        snprintf(dest, dn, "%s", to);
        rc = imap_cmd(&m, NULL, NULL, err, en, "UID MOVE %s %s", id, to) == 1;
    }
    imap_logout(&m);
    return rc ? 0 : -1;
}

/* Permanently delete: mark \Deleted, then UID EXPUNGE only those UIDs.
 * The server removes the files - there is no way back after this. */
int mb_purge(const creds_t *c, const char *folder, const char *idset, char *err, size_t en) {
    imap_c m;
    int rc;
    if (!is_imap_folder(folder) || !valid_uidset(idset)) {
        snprintf(err, en, "Invalid folder or message id");
        return -1;
    }
    if (open_imap(&m, c, err, en) != 0) return -1;
    rc = imap_select(&m, folder, NULL, err, en) == 1 &&
         imap_cmd(&m, NULL, NULL, err, en, "UID STORE %s +FLAGS.SILENT (\\Deleted)", idset) == 1 &&
         imap_cmd(&m, NULL, NULL, err, en, "UID EXPUNGE %s", idset) == 1;
    imap_logout(&m);
    return rc ? 0 : -1;
}

int mb_delete_local(const creds_t *c, const char *id, char *err, size_t en) {
    char path[1100];
    if (!valid_local_id(id)) {
        snprintf(err, en, "Invalid message id");
        return -1;
    }
    snprintf(path, sizeof path, "%s/%s/%s.eml", g_localdir, c->user, id);
    if (unlink(path) != 0) {
        snprintf(err, en, "This message is no longer on this computer");
        return -1;
    }
    return 0;
}

/* ---------- addresses ---------- */

/* Parse "a@x, B <b@x>; c@x" into rc[] (deduplicated) and a clean header list. */
int addr_list_parse(const char *in, char rc[][256], int *nr, int max, sbuf *hdr, char *bad, size_t bn) {
    char buf[4096], *tok, *save, *p;
    if (!in) return 0;
    snprintf(buf, sizeof buf, "%s", in);
    for (p = buf; *p; p++)
        if (*p == ';') *p = ',';
    for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        char a[256], *s = tok, *e, *lt = strchr(tok, '<');
        size_t l;
        int i, dup = 0;
        if (lt) {
            s = lt + 1;
            e = strchr(s, '>');
            if (!e) e = s + strlen(s);
        } else {
            e = s + strlen(s);
        }
        while (s < e && isspace((unsigned char)*s)) s++;
        while (e > s && isspace((unsigned char)e[-1])) e--;
        l = (size_t)(e - s);
        if (l == 0) continue;
        if (l >= sizeof a) {
            snprintf(bad, bn, "%.60s...", s);
            return -1;
        }
        memcpy(a, s, l);
        a[l] = '\0';
        str_lower(a);
        if (!valid_email(a)) {
            snprintf(bad, bn, "%s", a);
            return -1;
        }
        if (hdr->len) sb_puts(hdr, ", ");
        sb_puts(hdr, a);
        for (i = 0; i < *nr; i++)
            if (!strcmp(rc[i], a)) dup = 1;
        if (dup) continue;
        if (*nr >= max) {
            snprintf(bad, bn, "too many recipients (at most %d)", max);
            return -1;
        }
        snprintf(rc[(*nr)++], 256, "%s", a);
    }
    return 0;
}

/* ---------- drafts ---------- */

void draft_init(draft_t *d) {
    memset(d, 0, sizeof *d);
    sb_init(&d->body);
}

void draft_free(draft_t *d) {
    int i;
    for (i = 0; i < d->natt; i++) free(d->att[i].data);
    sb_free(&d->body);
    free(d->orig);
    memset(d, 0, sizeof *d);
}

int draft_empty(const draft_t *d) {
    const char *p;
    if (d->to[0] || d->cc[0] || d->bcc[0] || d->subject[0] || d->natt) return 0;
    for (p = d->body.data; p && *p; p++)
        if (!isspace((unsigned char)*p)) return 0;
    return 1;
}

/* Load a message from the Drafts folder into an editable draft. */
void draft_from_message(draft_t *d, const char *raw, size_t len) {
    mime_msg mm;
    int i;
    mime_header_decoded(raw, len, "To", d->to, sizeof d->to);
    mime_header_decoded(raw, len, "Cc", d->cc, sizeof d->cc);
    mime_header_decoded(raw, len, "Bcc", d->bcc, sizeof d->bcc);
    mime_header_decoded(raw, len, "Subject", d->subject, sizeof d->subject);
    mime_header(raw, len, "Message-ID", d->msgid, sizeof d->msgid);
    mime_header(raw, len, "In-Reply-To", d->in_reply_to, sizeof d->in_reply_to);
    mime_header(raw, len, "References", d->references, sizeof d->references);
    mime_parse(&mm, raw, len);
    sb_clear(&d->body);
    sb_puts(&d->body, mm.text);
    for (i = 0; i < mm.natt && d->natt < MAX_ATT; i++) { /* take over the decoded attachments */
        d->att[d->natt++] = mm.att[i];
        mm.att[i].data = NULL;
    }
    mime_free(&mm);
}

static char *build_draft(const creds_t *c, draft_t *d, const char *to, const char *cc, const char *bcc,
                         size_t *len) {
    char from[200];
    mime_spec s;
    snprintf(from, sizeof from, "%s", c->addr);
    if (!d->msgid[0]) mime_new_id(d->msgid, sizeof d->msgid); /* stays the same for every save and the send */
    memset(&s, 0, sizeof s);
    s.from = from;
    s.from_name = c->name;
    s.to = to;
    s.cc = cc;
    s.bcc = bcc;
    s.subject = d->subject;
    s.body = d->body.data ? d->body.data : "";
    s.message_id = d->msgid;
    s.in_reply_to = d->in_reply_to;
    s.references = d->references;
    s.atts = d->att;
    s.natt = d->natt;
    return mime_build(&s, len);
}

/* Remove one message from a folder for good, on an open connection. */
static void purge_on(imap_c *m, const char *folder, const char *uid) {
    char e[256];
    if (imap_select(m, folder, NULL, e, sizeof e) == 1 &&
        imap_cmd(m, NULL, NULL, e, sizeof e, "UID STORE %s +FLAGS.SILENT (\\Deleted)", uid) == 1)
        imap_cmd(m, NULL, NULL, e, sizeof e, "UID EXPUNGE %s", uid);
}

/* Save (or re-save) the draft in the Drafts folder on the server. The new
 * copy is appended first and only then is the old one removed, so a failure
 * at any point never loses the draft. */
int mb_save_draft(const creds_t *c, draft_t *d, char *err, size_t en) {
    imap_c m;
    size_t len;
    char *msg, *p;
    unsigned long v, uid;
    int rc = -1;
    msg = build_draft(c, d, d->to, d->cc, d->bcc, &len);
    if (open_imap(&m, c, err, en) != 0) {
        free(msg);
        return -1;
    }
    if (imap_append(&m, FOLDER_DRAFTS, "\\Seen \\Draft", msg, len, err, en) == 1) {
        /* read the new UID from "OK [APPENDUID validity uid]" before any other command */
        uid = 0;
        if ((p = strstr(m.ok, "[APPENDUID ")) != NULL && sscanf(p + 11, "%lu %lu", &v, &uid) != 2) uid = 0;
        if (d->uid[0]) purge_on(&m, FOLDER_DRAFTS, d->uid);
        d->uid[0] = '\0';
        if (uid) snprintf(d->uid, sizeof d->uid, "%lu", uid);
        d->dirty = 0;
        rc = 0;
    }
    imap_logout(&m);
    free(msg);
    return rc;
}

/* The server cannot be reached: keep the message on this computer instead,
 * as localmail/<user>/unsent-<date>-<random>.eml. It appears under "Saved on
 * this computer", where it can be opened and sent once the server is back. */
int mb_save_local(const creds_t *c, draft_t *d, char *err, size_t en) {
    char dir[700], path[1000], ts[32], rnd[9];
    size_t len;
    char *msg;
    time_t t = time(NULL);
    int rc;
    local_dir(c->user, dir, sizeof dir);
    if (mkdir_p(dir) != 0) {
        snprintf(err, en, "Cannot create the folder %s", dir);
        return -1;
    }
    if (!d->local_id[0]) {
        strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", localtime(&t));
        random_hex(rnd, 4);
        snprintf(d->local_id, sizeof d->local_id, "unsent-%s-%s", ts, rnd);
    }
    snprintf(path, sizeof path, "%s/%s.eml", dir, d->local_id);
    msg = build_draft(c, d, d->to, d->cc, d->bcc, &len);
    rc = write_file_atomic(path, msg, len);
    free(msg);
    if (rc != 0) snprintf(err, en, "Cannot write %s", path);
    return rc;
}

/* Cancel editing a draft: put the draft back exactly as it was. If auto-save
 * already replaced it on the server, the original is stored again and the
 * edited copy is removed. */
int mb_restore_original_draft(const creds_t *c, draft_t *d, char *err, size_t en) {
    imap_c m;
    unsigned long v, uid = 0;
    char *p;
    int rc = -1;
    if (!d->orig || !strcmp(d->uid, d->orig_uid)) return 0; /* nothing was saved: still the original */
    if (open_imap(&m, c, err, en) != 0) return -1;
    if (imap_append(&m, FOLDER_DRAFTS, "\\Seen \\Draft", d->orig, d->orig_len, err, en) == 1) {
        if ((p = strstr(m.ok, "[APPENDUID ")) != NULL && sscanf(p + 11, "%lu %lu", &v, &uid) != 2) uid = 0;
        if (d->uid[0]) purge_on(&m, FOLDER_DRAFTS, d->uid);
        snprintf(d->uid, sizeof d->uid, "%lu", uid);
        rc = 0;
    }
    imap_logout(&m);
    return rc;
}

/* Remove the draft's server copy (used by Discard). */
int mb_discard_draft(const creds_t *c, draft_t *d, char *err, size_t en) {
    int rc = 0;
    if (d->uid[0]) rc = mb_purge(c, FOLDER_DRAFTS, d->uid, err, en);
    if (rc == 0) d->uid[0] = '\0';
    return rc;
}

/* The Bcc line stays in the Sent copy but must never go out over SMTP. */
static void strip_bcc(char *msg, size_t *len) {
    char *hend = strstr(msg, "\r\n\r\n"), *b = strstr(msg, "\r\nBcc: "), *e;
    if (!b || (hend && b > hend)) return;
    b += 2;
    e = strstr(b, "\r\n");
    if (!e) return;
    e += 2;
    memmove(b, e, *len - (size_t)(e - msg) + 1);
    *len -= (size_t)(e - b);
}

int mb_send(const creds_t *c, draft_t *d, int *nrcpt, int *saved, char *err, size_t en) {
    char rc[MAX_RCPT][256], bad[300], from[200], e2[512];
    int nr = 0, ok = -1;
    sbuf to_h, cc_h, bcc_h;
    char *full = NULL, *wire = NULL;
    size_t flen, wlen;
    imap_c m;

    *nrcpt = 0;
    *saved = 0;
    sb_init(&to_h);
    sb_init(&cc_h);
    sb_init(&bcc_h);
    if (addr_list_parse(d->to, rc, &nr, MAX_RCPT, &to_h, bad, sizeof bad) < 0 ||
        addr_list_parse(d->cc, rc, &nr, MAX_RCPT, &cc_h, bad, sizeof bad) < 0 ||
        addr_list_parse(d->bcc, rc, &nr, MAX_RCPT, &bcc_h, bad, sizeof bad) < 0) {
        snprintf(err, en, "This address is not valid: %s", bad);
        goto out;
    }
    if (!to_h.len) {
        snprintf(err, en, "Add at least one recipient in To");
        goto out;
    }

    snprintf(from, sizeof from, "%s", c->addr);
    full = build_draft(c, d, to_h.data, cc_h.data, bcc_h.data, &flen);
    wire = malloc(flen + 1);
    if (!wire) {
        snprintf(err, en, "Out of memory");
        goto out;
    }
    memcpy(wire, full, flen + 1);
    wlen = flen;
    strip_bcc(wire, &wlen); /* Bcc recipients get an SMTP RCPT TO only */
    if (smtp_send(c->addr, c->pass, from, rc, nr, wire, wlen, err, en) != 0) goto out;
    *nrcpt = nr;
    ok = 0;

    /* Keep the sender's copy (with Bcc) in Sent, remove the draft and mark the
     * original message as answered - one IMAP session, seen by every device. */
    if (open_imap(&m, c, e2, sizeof e2) == 0) {
        if (imap_append(&m, FOLDER_SENT, "\\Seen", full, flen, e2, sizeof e2) == 1) *saved = 1;
        if (d->uid[0]) {
            purge_on(&m, FOLDER_DRAFTS, d->uid);
            d->uid[0] = '\0';
        }
        if (d->reply_uid[0] && is_imap_folder(d->reply_folder) &&
            imap_select(&m, d->reply_folder, NULL, e2, sizeof e2) == 1)
            imap_cmd(&m, NULL, NULL, e2, sizeof e2, "UID STORE %s +FLAGS.SILENT (\\Answered)", d->reply_uid);
        imap_logout(&m);
    }

out:
    free(full);
    free(wire);
    sb_free(&to_h);
    sb_free(&cc_h);
    sb_free(&bcc_h);
    return ok;
}
