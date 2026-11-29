/*
 * JSON API used by the web UI. Every mailbox operation is turned into a
 * real protocol exchange with the mail server:
 *
 *   sign in / folders / read / flags / delete  -> IMAP   (server copy)
 *   send                                        -> SMTP, then IMAP APPEND to Sent
 *   download to this machine                    -> POP3   (local copy)
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include <pthread.h>
#include <dirent.h>
#include <unistd.h>

/* ---------- sessions (browser cookie -> mail credentials) ---------- */

#define MAX_SESS 256
#define SESS_TTL (8 * 3600)

typedef struct {
    char sid[65];
    char user[64];
    char pass[128];
    time_t last;
} session_t;

static session_t g_sess[MAX_SESS];
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

typedef struct { char user[64]; char pass[128]; } creds_t;

static void sess_create(const char *u, const char *p, char *sid) {
    int i, slot = 0;
    time_t now = time(NULL), oldest = now + 1;
    random_hex(sid, 32);
    pthread_mutex_lock(&g_mu);
    for (i = 0; i < MAX_SESS; i++) {
        if (!g_sess[i].sid[0] || now - g_sess[i].last > SESS_TTL) {
            slot = i;
            break;
        }
        if (g_sess[i].last < oldest) {
            oldest = g_sess[i].last;
            slot = i;
        }
    }
    snprintf(g_sess[slot].sid, sizeof g_sess[slot].sid, "%s", sid);
    snprintf(g_sess[slot].user, sizeof g_sess[slot].user, "%s", u);
    snprintf(g_sess[slot].pass, sizeof g_sess[slot].pass, "%s", p);
    g_sess[slot].last = now;
    pthread_mutex_unlock(&g_mu);
}

static int sess_get(const char *sid, creds_t *c) {
    int i, ok = 0;
    time_t now = time(NULL);
    pthread_mutex_lock(&g_mu);
    for (i = 0; i < MAX_SESS; i++) {
        if (g_sess[i].sid[0] && !strcmp(g_sess[i].sid, sid) && now - g_sess[i].last <= SESS_TTL) {
            snprintf(c->user, sizeof c->user, "%s", g_sess[i].user);
            snprintf(c->pass, sizeof c->pass, "%s", g_sess[i].pass);
            g_sess[i].last = now;
            ok = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_mu);
    return ok;
}

static void sess_drop(const char *sid) {
    int i;
    pthread_mutex_lock(&g_mu);
    for (i = 0; i < MAX_SESS; i++)
        if (g_sess[i].sid[0] && !strcmp(g_sess[i].sid, sid)) memset(&g_sess[i], 0, sizeof g_sess[i]);
    pthread_mutex_unlock(&g_mu);
}

static int auth(int fd, http_req *r, creds_t *c) {
    if (r->sid[0] && sess_get(r->sid, c)) return 1;
    http_error(fd, 401, "Please sign in");
    return 0;
}

/* ---------- helpers ---------- */

static const char *clean_err(const char *e) {
    if (*e == '[') {
        const char *p = strstr(e, "] ");
        if (p) return p + 2;
    }
    return e;
}

static int is_imap_folder(const char *f) { return f && (!strcmp(f, "INBOX") || !strcmp(f, "Sent")); }
static int is_local(const char *f) { return f && !strcmp(f, "Local"); }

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

static void local_dir(const char *user, char *out, size_t n) { snprintf(out, n, "%s/%s", g_localdir, user); }

static int open_imap(int fd, imap_c *m, const creds_t *c) {
    char err[512];
    if (imap_connect(m, err, sizeof err) != 0) {
        http_error(fd, 502, err);
        return 0;
    }
    if (imap_login(m, c->user, c->pass, err, sizeof err) != 1) {
        imap_logout(m);
        http_error(fd, 401, "The mail server rejected your login. Please sign in again.");
        return 0;
    }
    return 1;
}

static void cb_exists(void *ctx, const char *line, const char *lit, size_t ll) {
    int n;
    (void)lit;
    (void)ll;
    char word[16];
    if (sscanf(line, "* %d %15s", &n, word) == 2 && !strcmp(word, "EXISTS")) *(int *)ctx = n;
}

static int imap_select(imap_c *m, const char *folder, int *exists, char *err, size_t en) {
    int ex = 0, rc = imap_cmd(m, cb_exists, &ex, err, en, "SELECT %s", folder);
    if (exists) *exists = ex;
    return rc;
}

/* Find "KEY <number>" in an untagged FETCH line. */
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

static void json_kv(sbuf *b, const char *key, const char *val, int comma) {
    sb_printf(b, "%s\"%s\":", comma ? "," : "", key);
    sb_json_str(b, val);
}

static void json_summary(sbuf *b, const char *id, const char *hdr, size_t hl, int seen, long size) {
    char from[512], to[2048], subj[1024], date[128], ct[256];
    mime_header_decoded(hdr, hl, "From", from, sizeof from);
    mime_header_decoded(hdr, hl, "To", to, sizeof to);
    mime_header_decoded(hdr, hl, "Subject", subj, sizeof subj);
    mime_header(hdr, hl, "Date", date, sizeof date);
    mime_header(hdr, hl, "Content-Type", ct, sizeof ct);
    sb_puts(b, "{");
    json_kv(b, "id", id, 0);
    json_kv(b, "from", from, 1);
    json_kv(b, "to", to, 1);
    json_kv(b, "subject", subj, 1);
    json_kv(b, "date", date, 1);
    sb_printf(b, ",\"seen\":%s,\"size\":%ld,\"attach\":%s}", seen ? "true" : "false", size,
              !strncasecmp(ct, "multipart/mixed", 15) ? "true" : "false");
}

/* ---------- account endpoints ---------- */

static void api_config(int fd) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{");
    json_kv(&b, "domain", g_domain, 0);
    sb_puts(&b, "}");
    http_json(fd, 200, NULL, &b);
    sb_free(&b);
}

static void api_register(int fd, http_req *r) {
    form_t f;
    const char *u0, *p;
    char u[64], err[512];
    imap_c m;
    sbuf cmd, b;
    int rc;
    form_parse(&f, r->body);
    u0 = form_get(&f, "user");
    p = form_get(&f, "pass");
    snprintf(u, sizeof u, "%s", u0 ? u0 : "");
    str_lower(u);
    if (!valid_username(u)) {
        http_error(fd, 400, "Username must be 1-31 characters: a-z, 0-9, dot, underscore or hyphen, starting with a letter or digit");
        return;
    }
    if (!p || !*p || strlen(p) > 100 || strpbrk(p, "\r\n\"\\")) {
        http_error(fd, 400, "Password must be 1-100 characters (no quotes or backslashes)");
        return;
    }
    if (imap_connect(&m, err, sizeof err) != 0) {
        http_error(fd, 502, err);
        return;
    }
    sb_init(&cmd);
    imap_quote(&cmd, u);
    sb_puts(&cmd, " ");
    imap_quote(&cmd, p);
    rc = imap_cmd(&m, NULL, NULL, err, sizeof err, "XREGISTER %s", cmd.data);
    sb_free(&cmd);
    imap_logout(&m);
    if (rc != 1) {
        http_error(fd, 400, clean_err(err));
        return;
    }
    sb_init(&b);
    sb_printf(&b, "{\"ok\":true,\"address\":\"%s@%s\"}", u, g_domain);
    http_json(fd, 200, NULL, &b);
    sb_free(&b);
}

static void api_login(int fd, http_req *r) {
    form_t f;
    const char *u0, *p;
    char u[64], err[512], sid[65], cookie[200];
    imap_c m;
    sbuf b;
    int rc;
    form_parse(&f, r->body);
    u0 = form_get(&f, "user");
    p = form_get(&f, "pass");
    snprintf(u, sizeof u, "%s", u0 ? u0 : "");
    str_lower(u);
    if (!valid_username(u) || !p || !*p || strlen(p) > 100) {
        http_error(fd, 401, "Invalid username or password");
        return;
    }
    if (imap_connect(&m, err, sizeof err) != 0) {
        http_error(fd, 502, err);
        return;
    }
    rc = imap_login(&m, u, p, err, sizeof err);
    imap_logout(&m);
    if (rc != 1) {
        http_error(fd, 401, "Invalid username or password");
        return;
    }
    sess_create(u, p, sid);
    snprintf(cookie, sizeof cookie, "Set-Cookie: sid=%s; Path=/; HttpOnly; SameSite=Strict\r\n", sid);
    sb_init(&b);
    sb_printf(&b, "{\"user\":\"%s\",\"address\":\"%s@%s\"}", u, u, g_domain);
    http_json(fd, 200, cookie, &b);
    sb_free(&b);
}

static void api_logout(int fd, http_req *r) {
    sbuf b;
    if (r->sid[0]) sess_drop(r->sid);
    sb_init(&b);
    sb_puts(&b, "{\"ok\":true}");
    http_json(fd, 200, "Set-Cookie: sid=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict\r\n", &b);
    sb_free(&b);
}

static void api_me(int fd, http_req *r) {
    creds_t c;
    sbuf b;
    sb_init(&b);
    if (r->sid[0] && sess_get(r->sid, &c))
        sb_printf(&b, "{\"user\":\"%s\",\"address\":\"%s@%s\"}", c.user, c.user, g_domain);
    else
        sb_puts(&b, "{\"user\":null}");
    http_json(fd, 200, NULL, &b);
    sb_free(&b);
}

/* ---------- reading ---------- */

typedef struct { sbuf *b; int count; } list_ctx;

static void cb_list(void *ctx, const char *line, const char *lit, size_t ll) {
    list_ctx *lc = ctx;
    char id[24];
    long uid;
    if (!lit || !strstr(line, " FETCH (")) return;
    uid = fetch_num(line, "UID");
    if (uid <= 0) return;
    snprintf(id, sizeof id, "%ld", uid);
    if (lc->count++) sb_puts(lc->b, ",");
    json_summary(lc->b, id, lit, ll, fetch_seen(line), fetch_num(line, "RFC822.SIZE"));
}

static void api_messages(int fd, http_req *r) {
    creds_t c;
    form_t q;
    const char *folder;
    sbuf b;
    if (!auth(fd, r, &c)) return;
    form_parse(&q, r->query);
    folder = form_get(&q, "folder");
    sb_init(&b);
    sb_puts(&b, "{\"messages\":[");

    if (is_local(folder)) {
        char dir[700];
        DIR *d;
        struct dirent *e;
        int count = 0;
        local_dir(c.user, dir, sizeof dir);
        if ((d = opendir(dir)) != NULL) {
            while ((e = readdir(d)) != NULL) {
                size_t nl = strlen(e->d_name), len;
                char path[1100], id[256], *data;
                if (nl < 5 || strcmp(e->d_name + nl - 4, ".eml") != 0 || e->d_name[0] == '.') continue;
                snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
                if (!(data = read_file(path, &len))) continue;
                snprintf(id, sizeof id, "%.*s", (int)(nl - 4), e->d_name);
                if (count++) sb_puts(&b, ",");
                json_summary(&b, id, data, len, 1, (long)len);
                free(data);
            }
            closedir(d);
        }
    } else if (is_imap_folder(folder)) {
        imap_c m;
        char err[512];
        int exists = 0;
        list_ctx lc;
        lc.b = &b;
        lc.count = 0;
        if (!open_imap(fd, &m, &c)) {
            sb_free(&b);
            return;
        }
        if (imap_select(&m, folder, &exists, err, sizeof err) != 1 ||
            (exists > 0 &&
             imap_cmd(&m, cb_list, &lc, err, sizeof err, "UID FETCH 1:* (UID FLAGS RFC822.SIZE BODY.PEEK[HEADER])") != 1)) {
            imap_logout(&m);
            sb_free(&b);
            http_error(fd, 502, err);
            return;
        }
        imap_logout(&m);
    } else {
        sb_free(&b);
        http_error(fd, 400, "Unknown folder");
        return;
    }
    sb_puts(&b, "]}");
    http_json(fd, 200, NULL, &b);
    sb_free(&b);
}

typedef struct { sbuf *data; int got; } body_ctx;

static void cb_body(void *ctx, const char *line, const char *lit, size_t ll) {
    body_ctx *bc = ctx;
    if (lit && !bc->got && strstr(line, " FETCH (")) {
        sb_append(bc->data, lit, ll);
        bc->got = 1;
    }
}

/* Load a full message. Returns malloc'd data, or NULL after sending an error. */
static char *load_message(int fd, const creds_t *c, const char *folder, const char *id, int peek, size_t *len) {
    imap_c m;
    char err[512];
    sbuf data;
    body_ctx bc;

    if (is_local(folder)) {
        char path[1100], *d;
        if (!valid_local_id(id)) {
            http_error(fd, 400, "Invalid message id");
            return NULL;
        }
        snprintf(path, sizeof path, "%s/%s/%s.eml", g_localdir, c->user, id);
        d = read_file(path, len);
        if (!d) http_error(fd, 404, "Message not found");
        return d;
    }
    if (!is_imap_folder(folder)) {
        http_error(fd, 400, "Unknown folder");
        return NULL;
    }
    if (!valid_uid(id)) {
        http_error(fd, 400, "Invalid message id");
        return NULL;
    }
    if (!open_imap(fd, &m, c)) return NULL;
    sb_init(&data);
    bc.data = &data;
    bc.got = 0;
    /* BODY[] marks the message \Seen on the server; BODY.PEEK[] does not */
    if (imap_select(&m, folder, NULL, err, sizeof err) != 1 ||
        imap_cmd(&m, cb_body, &bc, err, sizeof err, "UID FETCH %s (UID FLAGS %s)", id, peek ? "BODY.PEEK[]" : "BODY[]") != 1) {
        imap_logout(&m);
        sb_free(&data);
        http_error(fd, 502, err);
        return NULL;
    }
    imap_logout(&m);
    if (!bc.got) {
        sb_free(&data);
        http_error(fd, 404, "Message not found");
        return NULL;
    }
    *len = data.len;
    return data.data;
}

static void api_message(int fd, http_req *r) {
    creds_t c;
    form_t q;
    const char *folder, *id;
    char *raw, from[512], to[2048], cc[2048], subj[1024], date[128];
    size_t len;
    mime_msg mm;
    sbuf b;
    int i;
    if (!auth(fd, r, &c)) return;
    form_parse(&q, r->query);
    folder = form_get(&q, "folder");
    id = form_get(&q, "id");
    if (!(raw = load_message(fd, &c, folder, id, 0, &len))) return;

    mime_header_decoded(raw, len, "From", from, sizeof from);
    mime_header_decoded(raw, len, "To", to, sizeof to);
    mime_header_decoded(raw, len, "Cc", cc, sizeof cc);
    mime_header_decoded(raw, len, "Subject", subj, sizeof subj);
    mime_header(raw, len, "Date", date, sizeof date);
    mime_parse(&mm, raw, len);

    sb_init(&b);
    sb_puts(&b, "{");
    json_kv(&b, "id", id, 0);
    json_kv(&b, "from", from, 1);
    json_kv(&b, "to", to, 1);
    json_kv(&b, "cc", cc, 1);
    json_kv(&b, "subject", subj, 1);
    json_kv(&b, "date", date, 1);
    json_kv(&b, "body", mm.text, 1);
    sb_printf(&b, ",\"size\":%zu,\"attachments\":[", len);
    for (i = 0; i < mm.natt; i++) {
        sb_printf(&b, "%s{\"part\":%d", i ? "," : "", i);
        json_kv(&b, "name", mm.att[i].name, 1);
        json_kv(&b, "type", mm.att[i].type, 1);
        sb_printf(&b, ",\"size\":%zu}", mm.att[i].len);
    }
    sb_puts(&b, "]}");
    http_json(fd, 200, NULL, &b);
    sb_free(&b);
    mime_free(&mm);
    free(raw);
}

static void api_raw(int fd, http_req *r) {
    creds_t c;
    form_t q;
    char *raw;
    size_t len;
    if (!auth(fd, r, &c)) return;
    form_parse(&q, r->query);
    if (!(raw = load_message(fd, &c, form_get(&q, "folder"), form_get(&q, "id"), 1, &len))) return;
    http_reply(fd, 200, "text/plain; charset=utf-8", NULL, raw, len);
    free(raw);
}

static int safe_inline_image(const char *t) {
    return !strcmp(t, "image/png") || !strcmp(t, "image/jpeg") || !strcmp(t, "image/gif") ||
           !strcmp(t, "image/webp") || !strcmp(t, "image/bmp");
}

static int safe_ctype(const char *t) {
    const char *p;
    if (!*t || !strchr(t, '/')) return 0;
    for (p = t; *p; p++)
        if (!(isalnum((unsigned char)*p) || strchr("./+-", *p))) return 0;
    return 1;
}

static void api_attachment(int fd, http_req *r) {
    creds_t c;
    form_t q;
    const char *ps, *inl;
    char *raw, ascii[256], pct[800], extra[1400];
    size_t len, k, o = 0;
    int part, show_inline;
    mime_msg mm;
    mime_att *a;
    if (!auth(fd, r, &c)) return;
    form_parse(&q, r->query);
    ps = form_get(&q, "part");
    inl = form_get(&q, "inline");
    part = ps ? atoi(ps) : -1;
    if (!(raw = load_message(fd, &c, form_get(&q, "folder"), form_get(&q, "id"), 1, &len))) return;
    mime_parse(&mm, raw, len);
    free(raw);
    if (part < 0 || part >= mm.natt) {
        mime_free(&mm);
        http_error(fd, 404, "Attachment not found");
        return;
    }
    a = &mm.att[part];
    for (k = 0; a->name[k] && k + 1 < sizeof ascii; k++) {
        unsigned char ch = (unsigned char)a->name[k];
        ascii[k] = (isalnum(ch) || ch == '.' || ch == '-' || ch == '_' || ch == ' ') ? (char)ch : '_';
    }
    ascii[k] = '\0';
    for (k = 0; a->name[k] && o + 4 < sizeof pct; k++) {
        unsigned char ch = (unsigned char)a->name[k];
        if (isalnum(ch) || ch == '.' || ch == '-' || ch == '_') pct[o++] = (char)ch;
        else o += (size_t)snprintf(pct + o, sizeof pct - o, "%%%02X", ch);
    }
    pct[o] = '\0';
    show_inline = inl && !strcmp(inl, "1") && safe_inline_image(a->type);
    snprintf(extra, sizeof extra, "Content-Disposition: %s; filename=\"%s\"; filename*=UTF-8''%s\r\n",
             show_inline ? "inline" : "attachment", ascii, pct);
    http_reply(fd, 200, safe_ctype(a->type) ? a->type : "application/octet-stream", extra, a->data, a->len);
    mime_free(&mm);
}

/* ---------- writing ---------- */

static int valid_email(const char *a) {
    const char *at = strchr(a, '@'), *p;
    if (!at || at == a || !at[1] || strchr(at + 1, '@')) return 0;
    for (p = a; *p; p++)
        if (!(isalnum((unsigned char)*p) || strchr("@._-+", *p))) return 0;
    return 1;
}

/* Parse "a@x, B <b@x>; c@x" into rc[] (deduplicated) and a clean header list. */
static int add_addrs(const char *in, char rc[][256], int *nr, int max, sbuf *hdr, char *bad, size_t bn) {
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
            snprintf(bad, bn, "too many recipients (max %d)", max);
            return -1;
        }
        snprintf(rc[(*nr)++], 256, "%s", a);
    }
    return 0;
}

#define MAX_RCPT 50
#define MAX_ATT 20
#define MAX_ATT_TOTAL (10 * 1024 * 1024)

static void api_send(int fd, http_req *r) {
    creds_t c;
    form_t f;
    char rc[MAX_RCPT][256];
    mime_att atts[MAX_ATT];
    int nr = 0, natt = 0, n, i, saved = 0;
    sbuf to_h, cc_h, bcc_h, b;
    char bad[300], from[200], err[512], msgbuf[800];
    const char *subject, *body, *cnt;
    size_t total = 0, mlen;
    char *msg = NULL;
    imap_c m;

    if (!auth(fd, r, &c)) return;
    form_parse(&f, r->body);
    sb_init(&to_h);
    sb_init(&cc_h);
    sb_init(&bcc_h);

    if (add_addrs(form_get(&f, "to"), rc, &nr, MAX_RCPT, &to_h, bad, sizeof bad) < 0 ||
        add_addrs(form_get(&f, "cc"), rc, &nr, MAX_RCPT, &cc_h, bad, sizeof bad) < 0 ||
        add_addrs(form_get(&f, "bcc"), rc, &nr, MAX_RCPT, &bcc_h, bad, sizeof bad) < 0) {
        snprintf(msgbuf, sizeof msgbuf, "Invalid recipient: %s", bad);
        http_error(fd, 400, msgbuf);
        goto out;
    }
    if (!to_h.len) {
        http_error(fd, 400, "Please add at least one recipient in To");
        goto out;
    }

    cnt = form_get(&f, "att_count");
    n = cnt ? atoi(cnt) : 0;
    if (n < 0 || n > MAX_ATT) {
        http_error(fd, 400, "Too many attachments (max 20)");
        goto out;
    }
    for (i = 0; i < n; i++) {
        char k[32];
        const char *nm, *ty, *da;
        snprintf(k, sizeof k, "att%d_name", i);
        nm = form_get(&f, k);
        snprintf(k, sizeof k, "att%d_type", i);
        ty = form_get(&f, k);
        snprintf(k, sizeof k, "att%d_data", i);
        da = form_get(&f, k);
        if (!nm || !da) continue;
        snprintf(atts[natt].name, sizeof atts[natt].name, "%s", nm);
        snprintf(atts[natt].type, sizeof atts[natt].type, "%s", ty && *ty ? ty : "application/octet-stream");
        atts[natt].data = b64_decode(da, strlen(da), &atts[natt].len);
        total += atts[natt].len;
        natt++;
    }
    if (total > MAX_ATT_TOTAL) {
        http_error(fd, 400, "Attachments exceed the 10 MB limit");
        goto out;
    }

    subject = form_get(&f, "subject");
    body = form_get(&f, "body");
    snprintf(from, sizeof from, "%s@%s", c.user, g_domain);
    /* Bcc recipients get RCPT TO only - they never appear in the headers */
    msg = mime_build(from, to_h.data, cc_h.data, subject ? subject : "", body ? body : "", atts, natt, &mlen);

    if (smtp_send(c.user, c.pass, from, rc, nr, msg, mlen, err, sizeof err) != 0) {
        snprintf(msgbuf, sizeof msgbuf, "Not sent. Server said: %s", err);
        http_error(fd, (err[0] == '5' || err[0] == '4') ? 400 : 502, msgbuf);
        goto out;
    }
    log_line("[CLIENT] %s sent a message to %d recipient(s), %zu bytes, %d attachment(s)", from, nr, mlen, natt);

    /* keep the sender's copy on the server: IMAP APPEND to Sent */
    if (imap_connect(&m, err, sizeof err) == 0) {
        if (imap_login(&m, c.user, c.pass, err, sizeof err) == 1 &&
            imap_append(&m, "Sent", "\\Seen", msg, mlen, err, sizeof err) == 1)
            saved = 1;
        imap_logout(&m);
    }
    sb_init(&b);
    sb_printf(&b, "{\"ok\":true,\"recipients\":%d", nr);
    if (!saved) sb_puts(&b, ",\"warning\":\"Message sent, but it could not be saved to Sent\"");
    sb_puts(&b, "}");
    http_json(fd, 200, NULL, &b);
    sb_free(&b);

out:
    free(msg);
    for (i = 0; i < natt; i++) free(atts[i].data);
    sb_free(&to_h);
    sb_free(&cc_h);
    sb_free(&bcc_h);
}

static void reply_ok(int fd) {
    sbuf b;
    sb_init(&b);
    sb_puts(&b, "{\"ok\":true}");
    http_json(fd, 200, NULL, &b);
    sb_free(&b);
}

static void api_flag(int fd, http_req *r) {
    creds_t c;
    form_t f;
    const char *folder, *id, *seen;
    imap_c m;
    char err[512];
    if (!auth(fd, r, &c)) return;
    form_parse(&f, r->body);
    folder = form_get(&f, "folder");
    id = form_get(&f, "id");
    seen = form_get(&f, "seen");
    if (!is_imap_folder(folder) || !valid_uid(id)) {
        http_error(fd, 400, "Read/unread flags exist only on server folders");
        return;
    }
    if (!open_imap(fd, &m, &c)) return;
    if (imap_select(&m, folder, NULL, err, sizeof err) != 1 ||
        imap_cmd(&m, NULL, NULL, err, sizeof err, "UID STORE %s %sFLAGS.SILENT (\\Seen)", id,
                 seen && !strcmp(seen, "1") ? "+" : "-") != 1) {
        imap_logout(&m);
        http_error(fd, 502, err);
        return;
    }
    imap_logout(&m);
    reply_ok(fd);
}

static void api_delete(int fd, http_req *r) {
    creds_t c;
    form_t f;
    const char *folder, *id;
    imap_c m;
    char err[512];
    if (!auth(fd, r, &c)) return;
    form_parse(&f, r->body);
    folder = form_get(&f, "folder");
    id = form_get(&f, "id");
    if (is_local(folder)) {
        char path[1100];
        if (!valid_local_id(id)) {
            http_error(fd, 400, "Invalid message id");
            return;
        }
        snprintf(path, sizeof path, "%s/%s/%s.eml", g_localdir, c.user, id);
        if (unlink(path) != 0) {
            http_error(fd, 404, "Message not found");
            return;
        }
        reply_ok(fd);
        return;
    }
    if (!is_imap_folder(folder) || !valid_uid(id)) {
        http_error(fd, 400, "Invalid folder or message id");
        return;
    }
    if (!open_imap(fd, &m, &c)) return;
    if (imap_select(&m, folder, NULL, err, sizeof err) != 1 ||
        imap_cmd(&m, NULL, NULL, err, sizeof err, "UID STORE %s +FLAGS.SILENT (\\Deleted)", id) != 1 ||
        imap_cmd(&m, NULL, NULL, err, sizeof err, "EXPUNGE") != 1) {
        imap_logout(&m);
        http_error(fd, 502, err);
        return;
    }
    imap_logout(&m);
    reply_ok(fd);
}

static void api_pop3(int fd, http_req *r) {
    creds_t c;
    form_t f;
    const char *keep;
    char dir[700], err[512];
    int dl, del, total;
    sbuf b;
    if (!auth(fd, r, &c)) return;
    form_parse(&f, r->body);
    keep = form_get(&f, "keep");
    local_dir(c.user, dir, sizeof dir);
    if (pop3_download(c.user, c.pass, dir, !(keep && !strcmp(keep, "0")), &dl, &del, &total, err, sizeof err) != 0) {
        http_error(fd, 502, err);
        return;
    }
    sb_init(&b);
    sb_printf(&b, "{\"downloaded\":%d,\"deleted\":%d,\"total\":%d}", dl, del, total);
    http_json(fd, 200, NULL, &b);
    sb_free(&b);
}

/* ---------- router ---------- */

void api_handle(int fd, http_req *r) {
    int get = !strcmp(r->method, "GET"), post = !strcmp(r->method, "POST");
    const char *p = r->path;

    if (get && (!strcmp(p, "/") || !strcmp(p, "/index.html"))) http_file(fd, "index.html", "text/html; charset=utf-8");
    else if (get && !strcmp(p, "/style.css")) http_file(fd, "style.css", "text/css; charset=utf-8");
    else if (get && !strcmp(p, "/app.js")) http_file(fd, "app.js", "application/javascript; charset=utf-8");
    else if (get && !strcmp(p, "/api/config")) api_config(fd);
    else if (get && !strcmp(p, "/api/me")) api_me(fd, r);
    else if (get && !strcmp(p, "/api/messages")) api_messages(fd, r);
    else if (get && !strcmp(p, "/api/message")) api_message(fd, r);
    else if (get && !strcmp(p, "/api/raw")) api_raw(fd, r);
    else if (get && !strcmp(p, "/api/attachment")) api_attachment(fd, r);
    else if (post && !strcmp(p, "/api/register")) api_register(fd, r);
    else if (post && !strcmp(p, "/api/login")) api_login(fd, r);
    else if (post && !strcmp(p, "/api/logout")) api_logout(fd, r);
    else if (post && !strcmp(p, "/api/send")) api_send(fd, r);
    else if (post && !strcmp(p, "/api/flag")) api_flag(fd, r);
    else if (post && !strcmp(p, "/api/delete")) api_delete(fd, r);
    else if (post && !strcmp(p, "/api/pop3")) api_pop3(fd, r);
    else http_error(fd, 404, "Not found");
}
