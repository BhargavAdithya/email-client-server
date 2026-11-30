/*
 * Mailbox operations. Every action is a real protocol exchange with the
 * mail server:
 *
 *   register / login / list / read / flags / delete   -> IMAP  (server copy)
 *   send                                              -> SMTP, then IMAP APPEND to Sent
 *   download                                          -> POP3  (local copy, see proto.c)
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <unistd.h>

#define MAX_RCPT 50

/* ---------- helpers ---------- */

void local_dir(const char *user, char *out, size_t n) { snprintf(out, n, "%s/%s", g_localdir, user); }

static int is_imap_folder(const char *f) { return f && (!strcmp(f, FOLDER_INBOX) || !strcmp(f, FOLDER_SENT)); }
static int is_local_folder(const char *f) { return f && !strcmp(f, FOLDER_LOCAL); }

static int valid_uid(const char *s) {
    size_t n = 0;
    if (!s) return 0;
    for (; s[n]; n++)
        if (!isdigit((unsigned char)s[n])) return 0;
    return n > 0 && n < 11;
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
    rc = imap_login(m, c->user, c->pass, err, en);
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

/* Find "KEY <number>" in an untagged FETCH response line. */
static long fetch_num(const char *line, const char *key) {
    size_t kl = strlen(key);
    const char *p = line;
    while ((p = strstr(p, key)) != NULL) {
        if (p > line && (p[-1] == ' ' || p[-1] == '(') && p[kl] == ' ') return strtol(p + kl + 1, NULL, 10);
        p += kl;
    }
    return -1;
}

static int fetch_seen(const char *line) {
    const char *p = strstr(line, "FLAGS ("), *e, *s;
    if (!p) return 0;
    e = strchr(p, ')');
    s = strstr(p, "\\Seen");
    return s && e && s < e;
}

/* ---------- accounts ---------- */

int mb_login(const char *u, const char *p, char *err, size_t en) {
    imap_c m;
    int rc;
    if (imap_connect(&m, err, en) != 0) return -1;
    rc = imap_login(&m, u, p, err, en);
    imap_logout(&m);
    if (rc == 0) snprintf(err, en, "Invalid username or password");
    return rc;
}

int mb_register(const char *u, const char *p, char *err, size_t en) {
    imap_c m;
    sbuf a;
    char e2[512] = "";
    int rc;
    if (imap_connect(&m, err, en) != 0) return -1;
    sb_init(&a);
    imap_quote(&a, u);
    sb_puts(&a, " ");
    imap_quote(&a, p);
    rc = imap_cmd(&m, NULL, NULL, e2, sizeof e2, "XREGISTER %s", a.data);
    sb_free(&a);
    imap_logout(&m);
    if (rc != 1) snprintf(err, en, "%s", clean_err(e2));
    return rc;
}

/* ---------- listing ---------- */

typedef struct { summary_t *a; int n, cap; } list_ctx;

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

static void fill(summary_t *s, const char *id, const char *hdr, size_t hl, int seen, long size) {
    char ct[256];
    snprintf(s->id, sizeof s->id, "%s", id);
    mime_header_decoded(hdr, hl, "From", s->from, sizeof s->from);
    mime_header_decoded(hdr, hl, "To", s->to, sizeof s->to);
    mime_header_decoded(hdr, hl, "Subject", s->subject, sizeof s->subject);
    mime_header(hdr, hl, "Date", s->date, sizeof s->date);
    mime_header(hdr, hl, "Content-Type", ct, sizeof ct);
    s->seen = seen;
    s->size = size;
    s->attach = !strncasecmp(ct, "multipart/mixed", 15);
}

static void cb_list(void *ctx, const char *line, const char *lit, size_t ll) {
    long uid;
    char id[24];
    if (!lit || !strstr(line, " FETCH (")) return;
    uid = fetch_num(line, "UID");
    if (uid <= 0) return;
    snprintf(id, sizeof id, "%ld", uid);
    fill(push(ctx), id, lit, ll, fetch_seen(line), fetch_num(line, "RFC822.SIZE"));
}

static int cmp_newest_first(const void *a, const void *b) {
    return strverscmp(((const summary_t *)b)->id, ((const summary_t *)a)->id);
}

int mb_list(const creds_t *c, const char *folder, summary_t **out, int *n, char *err, size_t en) {
    list_ctx l = {NULL, 0, 0};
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
                if (nl < 5 || strcmp(e->d_name + nl - 4, ".eml") != 0 || e->d_name[0] == '.') continue;
                snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
                if (!(data = read_file(path, &len))) continue;
                snprintf(id, sizeof id, "%.*s", (int)(nl - 4), e->d_name);
                fill(push(&l), id, data, len, 1, (long)len);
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
        if (!d) snprintf(err, en, "Local copy %s not found", id);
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
        snprintf(err, en, "Message %s not found on the server", id);
        return NULL;
    }
    *len = data.len;
    return data.data;
}

/* ---------- flags and delete ---------- */

int mb_set_seen(const creds_t *c, const char *folder, const char *id, int seen, char *err, size_t en) {
    imap_c m;
    int rc;
    if (!is_imap_folder(folder) || !valid_uid(id)) {
        snprintf(err, en, "Read/unread flags exist only on server folders");
        return -1;
    }
    if (open_imap(&m, c, err, en) != 0) return -1;
    rc = imap_select(&m, folder, NULL, err, en) == 1 &&
         imap_cmd(&m, NULL, NULL, err, en, "UID STORE %s %sFLAGS.SILENT (\\Seen)", id, seen ? "+" : "-") == 1;
    imap_logout(&m);
    return rc ? 0 : -1;
}

int mb_delete(const creds_t *c, const char *folder, const char *id, char *err, size_t en) {
    imap_c m;
    int rc;
    if (is_local_folder(folder)) {
        char path[1100];
        if (!valid_local_id(id)) {
            snprintf(err, en, "Invalid message id");
            return -1;
        }
        snprintf(path, sizeof path, "%s/%s/%s.eml", g_localdir, c->user, id);
        if (unlink(path) != 0) {
            snprintf(err, en, "Local copy %s not found", id);
            return -1;
        }
        return 0;
    }
    if (!is_imap_folder(folder) || !valid_uid(id)) {
        snprintf(err, en, "Invalid folder or message id");
        return -1;
    }
    if (open_imap(&m, c, err, en) != 0) return -1;
    rc = imap_select(&m, folder, NULL, err, en) == 1 &&
         imap_cmd(&m, NULL, NULL, err, en, "UID STORE %s +FLAGS.SILENT (\\Deleted)", id) == 1 &&
         imap_cmd(&m, NULL, NULL, err, en, "EXPUNGE") == 1;
    imap_logout(&m);
    return rc ? 0 : -1;
}

/* ---------- sending ---------- */

static int valid_email(const char *a) {
    const char *at = strchr(a, '@'), *p;
    if (!at || at == a || !at[1] || strchr(at + 1, '@')) return 0;
    for (p = a; *p; p++)
        if (!(isalnum((unsigned char)*p) || strchr("@._-+", *p))) return 0;
    return 1;
}

/* Parse "a@x, B <b@x>; c@x" into rc[] (deduplicated) and a clean header list. */
static int add_addrs(const char *in, char rc[][256], int *nr, sbuf *hdr, char *bad, size_t bn) {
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
        if (*nr >= MAX_RCPT) {
            snprintf(bad, bn, "too many recipients (max %d)", MAX_RCPT);
            return -1;
        }
        snprintf(rc[(*nr)++], 256, "%s", a);
    }
    return 0;
}

int mb_send(const creds_t *c, const char *to, const char *cc, const char *bcc, const char *subject,
            const char *body, const mime_att *atts, int natt, int *nrcpt, int *saved, char *err, size_t en) {
    char rc[MAX_RCPT][256], bad[300], from[200], e2[512];
    int nr = 0, ok = -1;
    sbuf to_h, cc_h, bcc_h;
    char *msg = NULL;
    size_t mlen;
    imap_c m;

    *nrcpt = 0;
    *saved = 0;
    sb_init(&to_h);
    sb_init(&cc_h);
    sb_init(&bcc_h);
    if (add_addrs(to, rc, &nr, &to_h, bad, sizeof bad) < 0 || add_addrs(cc, rc, &nr, &cc_h, bad, sizeof bad) < 0 ||
        add_addrs(bcc, rc, &nr, &bcc_h, bad, sizeof bad) < 0) {
        snprintf(err, en, "Invalid recipient: %s", bad);
        goto out;
    }
    if (!to_h.len) {
        snprintf(err, en, "At least one recipient in To is required");
        goto out;
    }

    snprintf(from, sizeof from, "%s@%s", c->user, g_domain);
    /* Bcc recipients get an SMTP RCPT TO only - they never appear in the headers */
    msg = mime_build(from, to_h.data, cc_h.data, subject, body, atts, natt, &mlen);
    if (smtp_send(c->user, c->pass, from, rc, nr, msg, mlen, err, en) != 0) goto out;
    *nrcpt = nr;
    ok = 0;

    /* keep the sender's copy on the server: IMAP APPEND to Sent */
    if (imap_connect(&m, e2, sizeof e2) == 0) {
        if (imap_login(&m, c->user, c->pass, e2, sizeof e2) == 1 &&
            imap_append(&m, FOLDER_SENT, "\\Seen", msg, mlen, e2, sizeof e2) == 1)
            *saved = 1;
        imap_logout(&m);
    }

out:
    free(msg);
    sb_free(&to_h);
    sb_free(&cc_h);
    sb_free(&bcc_h);
    return ok;
}
