/*
 * Building and parsing Internet messages:
 *   RFC 5322 headers, MIME multipart/mixed (RFC 2045/2046),
 *   quoted-printable and base64 bodies, RFC 2047 encoded words.
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>

/* ---------- headers ---------- */

/* Returns length of the header block; *bs = offset where the body starts. */
static size_t header_end(const char *m, size_t len, size_t *bs) {
    const char *p;
    if (len >= 2 && m[0] == '\r' && m[1] == '\n') {
        *bs = 2;
        return 0;
    }
    if (len >= 1 && m[0] == '\n') {
        *bs = 1;
        return 0;
    }
    p = memmem(m, len, "\r\n\r\n", 4);
    if (p) {
        *bs = (size_t)(p - m) + 4;
        return (size_t)(p - m) + 2;
    }
    p = memmem(m, len, "\n\n", 2);
    if (p) {
        *bs = (size_t)(p - m) + 2;
        return (size_t)(p - m) + 1;
    }
    *bs = len;
    return len;
}

/* Get an unfolded header value (raw, not decoded). Returns 1 if found. */
int mime_header(const char *msg, size_t len, const char *name, char *out, size_t on) {
    size_t bs, hl = header_end(msg, len, &bs), nl = strlen(name), i = 0, o = 0;
    out[0] = '\0';
    while (i < hl) {
        size_t e = i;
        while (e < hl && msg[e] != '\n') e++;
        if (e - i > nl && !strncasecmp(msg + i, name, nl) && msg[i + nl] == ':') {
            size_t j = i + nl + 1;
            for (;;) {
                while (j < e && (msg[j] == ' ' || msg[j] == '\t')) j++;
                if (o > 0 && j < e && o + 1 < on) out[o++] = ' ';
                for (; j < e; j++)
                    if (msg[j] != '\r' && o + 1 < on) out[o++] = msg[j];
                i = e + 1;
                if (i < hl && (msg[i] == ' ' || msg[i] == '\t')) { /* folded line */
                    e = i;
                    while (e < hl && msg[e] != '\n') e++;
                    j = i;
                    continue;
                }
                break;
            }
            while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '\t')) o--;
            out[o] = '\0';
            return 1;
        }
        i = e + 1;
    }
    return 0;
}

/* Get a parameter such as boundary= or filename= from a header value. */
static int mime_param(const char *v, const char *p, char *out, size_t on) {
    const char *s = v;
    size_t pl = strlen(p);
    out[0] = '\0';
    while ((s = strchr(s, ';')) != NULL) {
        s++;
        while (*s == ' ' || *s == '\t') s++;
        if (!strncasecmp(s, p, pl) && s[pl] == '=') {
            size_t o = 0;
            s += pl + 1;
            if (*s == '"') {
                s++;
                while (*s && *s != '"') {
                    if (*s == '\\' && s[1]) s++;
                    if (o + 1 < on) out[o++] = *s;
                    s++;
                }
            } else {
                while (*s && *s != ';' && *s != ' ') {
                    if (o + 1 < on) out[o++] = *s;
                    s++;
                }
            }
            out[o] = '\0';
            return 1;
        }
    }
    return 0;
}

static int hexv(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    c = toupper(c);
    return (c >= 'A' && c <= 'F') ? c - 'A' + 10 : 0;
}

/* Decode =?charset?B?...?= / =?charset?Q?...?= (text assumed UTF-8). */
static void rfc2047_decode(const char *in, char *out, size_t on) {
    size_t o = 0;
    const char *p = in;
    while (*p) {
        if (p[0] == '=' && p[1] == '?') {
            const char *q1 = strchr(p + 2, '?');
            if (q1 && strchr("BbQq", q1[1]) && q1[1] && q1[2] == '?') {
                const char *txt = q1 + 3, *end = strstr(txt, "?=");
                if (end) {
                    size_t tl = (size_t)(end - txt), k;
                    if (toupper((unsigned char)q1[1]) == 'B') {
                        size_t dl;
                        unsigned char *d = b64_decode(txt, tl, &dl);
                        for (k = 0; k < dl && o + 1 < on; k++) out[o++] = (char)d[k];
                        free(d);
                    } else {
                        for (k = 0; k < tl && o + 1 < on; k++) {
                            if (txt[k] == '_') out[o++] = ' ';
                            else if (txt[k] == '=' && k + 2 < tl &&isxdigit((unsigned char)txt[k + 1]) &&
                                     isxdigit((unsigned char)txt[k + 2])) {
                                out[o++] = (char)(hexv(txt[k + 1]) * 16 + hexv(txt[k + 2]));
                                k += 2;
                            } else out[o++] = txt[k];
                        }
                    }
                    p = end + 2;
                    { /* whitespace between two encoded words is dropped */
                        const char *w = p;
                        while (*w == ' ' || *w == '\t') w++;
                        if (w[0] == '=' && w[1] == '?') p = w;
                    }
                    continue;
                }
            }
        }
        if (o + 1 < on) out[o++] = *p;
        p++;
    }
    out[o] = '\0';
}

void mime_header_decoded(const char *msg, size_t len, const char *name, char *out, size_t on) {
    char raw[4096];
    mime_header(msg, len, name, raw, sizeof raw);
    rfc2047_decode(raw, out, on);
}

/* ---------- body decoding ---------- */

static unsigned char *qp_decode(const char *b, size_t n, size_t *outlen) {
    unsigned char *out = malloc(n + 1);
    size_t i = 0, o = 0;
    while (i < n) {
        if (b[i] == '=') {
            if (i + 1 < n && b[i + 1] == '\n') {
                i += 2;
                continue;
            }
            if (i + 2 < n && b[i + 1] == '\r' && b[i + 2] == '\n') {
                i += 3;
                continue;
            }
            if (i + 2 < n && isxdigit((unsigned char)b[i + 1]) && isxdigit((unsigned char)b[i + 2])) {
                out[o++] = (unsigned char)(hexv(b[i + 1]) * 16 + hexv(b[i + 2]));
                i += 3;
                continue;
            }
        }
        out[o++] = (unsigned char)b[i++];
    }
    out[o] = '\0';
    *outlen = o;
    return out;
}

static unsigned char *decode_cte(const char *cte, const char *b, size_t n, size_t *outlen) {
    unsigned char *out;
    if (!strncasecmp(cte, "base64", 6)) return b64_decode(b, n, outlen);
    if (!strncasecmp(cte, "quoted-printable", 16)) return qp_decode(b, n, outlen);
    out = malloc(n + 1);
    memcpy(out, b, n);
    out[n] = '\0';
    *outlen = n;
    return out;
}

static char *html_to_text(const char *h) {
    sbuf b;
    const char *p = h;
    sb_init(&b);
    while (*p) {
        if (*p == '<') {
            const char *e = strchr(p, '>');
            if (!e) break;
            if (!strncasecmp(p, "<style", 6) || !strncasecmp(p, "<script", 7)) {
                const char *c = strcasestr(e, p[2] == 't' || p[2] == 'T' ? "</style" : "</script");
                e = c ? strchr(c, '>') : NULL;
                if (!e) break;
            } else if (!strncasecmp(p, "<br", 3) || !strncasecmp(p, "</p", 3) || !strncasecmp(p, "</div", 5) ||
                       !strncasecmp(p, "</tr", 4) || !strncasecmp(p, "</li", 4) || !strncasecmp(p, "</h", 3)) {
                sb_puts(&b, "\n");
            }
            p = e + 1;
            continue;
        }
        if (*p == '&') {
            static const char *ents[][2] = {{"&amp;", "&"}, {"&lt;", "<"}, {"&gt;", ">"},
                                            {"&quot;", "\""}, {"&#39;", "'"}, {"&nbsp;", " "}};
            size_t k;
            int hit = 0;
            for (k = 0; k < sizeof ents / sizeof ents[0]; k++) {
                size_t l = strlen(ents[k][0]);
                if (!strncasecmp(p, ents[k][0], l)) {
                    sb_puts(&b, ents[k][1]);
                    p += l;
                    hit = 1;
                    break;
                }
            }
            if (hit) continue;
        }
        if (*p == '\r' || *p == '\n') sb_puts(&b, " ");
        else sb_append(&b, p, 1);
        p++;
    }
    return b.data;
}

/* ---------- MIME tree walk ---------- */

static void parse_entity(mime_msg *m, const char *p, size_t len, int depth);

static const char *find_delim(const char *start, const char *end, const char *d, size_t dl) {
    const char *s = start;
    while (s < end) {
        const char *f = memmem(s, (size_t)(end - s), d, dl);
        if (!f) return NULL;
        if (f == start || f[-1] == '\n') return f; /* must begin a line */
        s = f + 1;
    }
    return NULL;
}

static void parse_multipart(mime_msg *m, const char *body, size_t blen, const char *bnd, int depth) {
    char d[300];
    size_t dl;
    const char *end = body + blen, *cur;
    snprintf(d, sizeof d, "--%s", bnd);
    dl = strlen(d);
    cur = find_delim(body, end, d, dl);
    while (cur) {
        const char *ps = cur + dl, *next, *pe;
        if (ps + 1 < end && ps[0] == '-' && ps[1] == '-') break; /* closing delimiter */
        while (ps < end && *ps != '\n') ps++;
        if (ps < end) ps++;
        next = find_delim(ps, end, d, dl);
        pe = next ? next : end;
        if (pe > ps && pe[-1] == '\n') pe--;
        if (pe > ps && pe[-1] == '\r') pe--;
        parse_entity(m, ps, (size_t)(pe - ps), depth + 1);
        cur = next;
    }
}

static void parse_entity(mime_msg *m, const char *p, size_t len, int depth) {
    char ct[512], cte[64], cd[512], type[128], raw[512], fname[256], bnd[256];
    size_t bs, dl, k;
    unsigned char *d;
    int is_att;

    header_end(p, len, &bs);
    if (!mime_header(p, len, "Content-Type", ct, sizeof ct)) snprintf(ct, sizeof ct, "text/plain");
    if (!mime_header(p, len, "Content-Transfer-Encoding", cte, sizeof cte)) snprintf(cte, sizeof cte, "7bit");
    mime_header(p, len, "Content-Disposition", cd, sizeof cd);
    for (k = 0; ct[k] && ct[k] != ';' && k + 1 < sizeof type; k++) type[k] = (char)tolower((unsigned char)ct[k]);
    while (k > 0 && isspace((unsigned char)type[k - 1])) k--;
    type[k] = '\0';

    if (!strncmp(type, "multipart/", 10) && depth < 8 && mime_param(ct, "boundary", bnd, sizeof bnd) && bnd[0]) {
        parse_multipart(m, p + bs, len - bs, bnd, depth);
        return;
    }

    d = decode_cte(cte, p + bs, len - bs, &dl);
    fname[0] = '\0';
    if (mime_param(cd, "filename", raw, sizeof raw) || mime_param(ct, "name", raw, sizeof raw))
        rfc2047_decode(raw, fname, sizeof fname);
    is_att = !strncasecmp(cd, "attachment", 10) || fname[0] || strncmp(type, "text/", 5) != 0;

    if (!is_att && !strcmp(type, "text/plain") && !m->text) {
        m->text = (char *)d;
        return;
    }
    if (!is_att && !strcmp(type, "text/html") && !m->html) {
        m->html = (char *)d;
        return;
    }
    if (m->natt < MIME_MAX_ATT) {
        mime_att *a = &m->att[m->natt++];
        snprintf(a->name, sizeof a->name, "%s", fname[0] ? fname : "attachment");
        snprintf(a->type, sizeof a->type, "%s", type);
        a->data = d;
        a->len = dl;
        return;
    }
    free(d);
}

void mime_parse(mime_msg *m, const char *msg, size_t len) {
    memset(m, 0, sizeof *m);
    parse_entity(m, msg, len, 0);
    if (!m->text && m->html) m->text = html_to_text(m->html);
    if (!m->text) m->text = calloc(1, 1);
}

void mime_free(mime_msg *m) {
    int i;
    free(m->text);
    free(m->html);
    for (i = 0; i < m->natt; i++) free(m->att[i].data);
    memset(m, 0, sizeof *m);
}

/* ---------- building ---------- */

static void clean_header(char *dst, size_t n, const char *src) {
    size_t o = 0;
    for (; src && *src && o + 1 < n; src++) dst[o++] = (*src == '\r' || *src == '\n' || *src == '\t') ? ' ' : *src;
    dst[o] = '\0';
}

static int is_ascii(const char *s) {
    for (; *s; s++)
        if ((unsigned char)*s >= 0x80) return 0;
    return 1;
}

/* RFC 2047 encoded words, split on UTF-8 character boundaries. */
static void add_encoded_words(sbuf *b, const char *s, int fold) {
    size_t n = strlen(s), i = 0;
    int first = 1;
    while (i < n) {
        size_t take = n - i > 45 ? 45 : n - i;
        char *e;
        while (take > 1 && i + take < n && ((unsigned char)s[i + take] & 0xC0) == 0x80) take--;
        e = b64_encode((const unsigned char *)s + i, take, 0, NULL);
        if (!first) sb_puts(b, fold ? "\r\n " : " ");
        sb_printf(b, "=?UTF-8?B?%s?=", e);
        free(e);
        first = 0;
        i += take;
    }
}

static void qp_encode(sbuf *b, const char *s) {
    size_t n = strlen(s), i = 0;
    for (;;) {
        size_t e = i, le, k, col = 0;
        while (e < n && s[e] != '\n') e++;
        le = e;
        if (le > i && s[le - 1] == '\r') le--;
        for (k = i; k < le; k++) {
            unsigned char ch = (unsigned char)s[k];
            char tok[4];
            size_t tl = 1;
            int enc = ch == '=' || ch > 126 || (ch < 32 && ch != '\t') || ((ch == ' ' || ch == '\t') && k + 1 == le);
            if (enc) {
                snprintf(tok, sizeof tok, "=%02X", ch);
                tl = 3;
            } else {
                tok[0] = (char)ch;
            }
            if (col + tl > 75) { /* soft line break */
                sb_puts(b, "=\r\n");
                col = 0;
            }
            sb_append(b, tok, tl);
            col += tl;
        }
        sb_puts(b, "\r\n");
        if (e >= n) break;
        i = e + 1;
    }
}

static void safe_type(char *out, size_t n, const char *t) {
    const char *p;
    for (p = t; *p; p++)
        if (!(isalnum((unsigned char)*p) || strchr("./+-", *p))) break;
    if (!*t || *p || !strchr(t, '/') || strlen(t) >= n) snprintf(out, n, "application/octet-stream");
    else snprintf(out, n, "%s", t);
}

/* A new globally unique Message-ID such as <3f9a...e1.1764500000@inlook.test> */
void mime_new_id(char *out, size_t n) {
    char rnd[17];
    random_hex(rnd, 8);
    snprintf(out, n, "<%s.%ld@%s>", rnd, (long)time(NULL), g_domain);
}

/* "Mon, 30 Nov 2026 10:15:00 +0530" -> seconds since 1970 (UTC). */
time_t mime_time(const char *date) {
    struct tm tm;
    const char *p = strchr(date, ',');
    char *rest;
    long off = 0;
    memset(&tm, 0, sizeof tm);
    p = p ? p + 1 : date;
    while (*p == ' ') p++;
    rest = strptime(p, "%d %b %Y %H:%M:%S", &tm);
    if (!rest) return 0;
    while (*rest == ' ') rest++;
    if ((rest[0] == '+' || rest[0] == '-') && isdigit((unsigned char)rest[1])) {
        long v = strtol(rest + 1, NULL, 10);
        off = (v / 100) * 3600 + (v % 100) * 60;
        if (rest[0] == '-') off = -off;
    }
    return timegm(&tm) - off;
}

/* A header that holds Message-IDs: keep only "<...>" tokens, one per folded line. */
static void add_id_header(sbuf *b, const char *name, const char *ids) {
    const char *p = ids;
    int first = 1;
    if (!ids || !*ids) return;
    while ((p = strchr(p, '<')) != NULL) {
        const char *e = strchr(p, '>');
        size_t k;
        if (!e) break;
        for (k = 1; p + k < e; k++)
            if ((unsigned char)p[k] <= ' ' || p[k] == '<') break;
        if (p + k == e && e - p < 250) {
            if (first) sb_printf(b, "%s: ", name);
            else sb_puts(b, "\r\n ");
            sb_append(b, p, (size_t)(e - p + 1));
            first = 0;
        }
        p = e + 1;
    }
    if (!first) sb_puts(b, "\r\n");
}

char *mime_build(const mime_spec *s, size_t *outlen) {
    sbuf b;
    char date[64], rnd[17], bnd[64], subj[901], fname[256], ctype[128], id[256], hv[1100];
    const mime_att *atts = s->atts;
    const char *body = s->body ? s->body : "";
    int i, natt = s->natt;
    size_t k;

    sb_init(&b);
    rfc5322_date(date, sizeof date);
    random_hex(rnd, 8);
    clean_header(subj, sizeof subj, s->subject);
    if (s->message_id && s->message_id[0]) clean_header(id, sizeof id, s->message_id);
    else mime_new_id(id, sizeof id);

    clean_header(hv, sizeof hv, s->from);
    if (s->from_name && *s->from_name) { /* From: "Alice Smith" <alice@inlook.test> */
        char nm[200];
        clean_header(nm, sizeof nm, s->from_name);
        sb_puts(&b, "From: ");
        if (is_ascii(nm)) sb_printf(&b, "\"%s\"", nm);
        else add_encoded_words(&b, nm, 0); /* non-English letters: RFC 2047 */
        sb_printf(&b, " <%s>\r\n", hv);
    } else {
        sb_printf(&b, "From: %s\r\n", hv);
    }
    clean_header(hv, sizeof hv, s->to);
    sb_printf(&b, "To: %s\r\n", hv);
    if (s->cc && *s->cc) {
        clean_header(hv, sizeof hv, s->cc);
        sb_printf(&b, "Cc: %s\r\n", hv);
    }
    if (s->bcc && *s->bcc) { /* only in drafts and the sender's Sent copy, never on the wire */
        clean_header(hv, sizeof hv, s->bcc);
        sb_printf(&b, "Bcc: %s\r\n", hv);
    }
    sb_puts(&b, "Subject: ");
    if (is_ascii(subj)) sb_puts(&b, subj);
    else add_encoded_words(&b, subj, 1);
    sb_printf(&b, "\r\nDate: %s\r\nMessage-ID: %s\r\n", date, id);
    add_id_header(&b, "In-Reply-To", s->in_reply_to);
    add_id_header(&b, "References", s->references);
    sb_puts(&b, "MIME-Version: 1.0\r\nX-Mailer: Inlook Mail Client\r\n");

    if (natt == 0) {
        sb_puts(&b, "Content-Type: text/plain; charset=UTF-8\r\nContent-Transfer-Encoding: quoted-printable\r\n\r\n");
        qp_encode(&b, body);
    } else {
        snprintf(bnd, sizeof bnd, "----=_Part_%s", rnd);
        sb_printf(&b,
                  "Content-Type: multipart/mixed; boundary=\"%s\"\r\n\r\n"
                  "This is a multi-part message in MIME format.\r\n\r\n"
                  "--%s\r\nContent-Type: text/plain; charset=UTF-8\r\n"
                  "Content-Transfer-Encoding: quoted-printable\r\n\r\n",
                  bnd, bnd);
        qp_encode(&b, body);
        for (i = 0; i < natt; i++) {
            char *enc;
            sbuf nm;
            clean_header(fname, sizeof fname, atts[i].name);
            for (k = 0; fname[k]; k++)
                if (fname[k] == '"' || fname[k] == '\\' || fname[k] == '/') fname[k] = '_';
            if (!fname[0]) snprintf(fname, sizeof fname, "attachment");
            safe_type(ctype, sizeof ctype, atts[i].type);
            sb_init(&nm);
            if (is_ascii(fname)) sb_puts(&nm, fname);
            else add_encoded_words(&nm, fname, 0);
            sb_printf(&b,
                      "\r\n--%s\r\nContent-Type: %s; name=\"%s\"\r\n"
                      "Content-Disposition: attachment; filename=\"%s\"\r\n"
                      "Content-Transfer-Encoding: base64\r\n\r\n",
                      bnd, ctype, nm.data, nm.data);
            enc = b64_encode(atts[i].data, atts[i].len, 1, NULL);
            sb_puts(&b, enc);
            free(enc);
            sb_free(&nm);
        }
        sb_printf(&b, "\r\n--%s--\r\n", bnd);
    }
    *outlen = b.len;
    return b.data;
}
