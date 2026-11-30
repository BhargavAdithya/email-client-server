/*
 * Inlook mail client - terminal, menu driven.
 *
 * The screens use everyday words (New email, Inbox, Drafts, Trash...). Behind
 * them every action is a real protocol exchange with the mail server:
 *   SMTP - sending           IMAP - Inbox, Sent, Drafts, Trash (server copy)
 *   POP3 - "Download Inbox to this computer" (local copy)
 * Start with --trace to see every protocol line (C: client, S: server).
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <termios.h>
#include <sys/select.h>
#include <sys/stat.h>

char g_server[256] = "127.0.0.1";
int g_smtp_port = 2525, g_pop3_port = 1110, g_imap_port = 1143;
char g_domain[128] = "inlook.test";
char g_localdir[512] = "./localmail";
char g_dldir[512] = "./downloads";

static int g_eof = 0;
static int g_autosave_secs = 30;
static volatile sig_atomic_t g_intr = 0;   /* Ctrl-C while composing      */
static const creds_t *g_cc = NULL;         /* compose in progress (for    */
static draft_t *g_cd = NULL;               /*   periodic auto-save)       */

#define LINE "--------------------------------------------------------------------"
#define DLINE "===================================================================="

/* ===================== messages for people, not protocols ===================== */

static void between(const char *s, char open, char close, char *out, size_t n) {
    const char *a = strchr(s, open), *b = a ? strchr(a + 1, close) : NULL;
    if (a && b) snprintf(out, n, "%.*s", (int)(b - a - 1), a + 1);
    else out[0] = '\0';
}

/* Turn a server reply such as "550 5.1.1 <x@inlook.test>: ... User unknown"
 * into a sentence. The original text is still visible with --trace. */
static const char *friendly(const char *e, char *out, size_t n) {
    char a[256];
    between(e, '<', '>', a, sizeof a);
    if (strstr(e, "Cannot connect"))
        snprintf(out, n, "Cannot reach the mail server (%s). Check that it is running and reachable.", g_server);
    else if (strstr(e, "lost"))
        snprintf(out, n, "The connection to the mail server was lost. Please try again.");
    else if (strstr(e, "User unknown"))
        snprintf(out, n, "There is no mailbox called %s.", a[0] ? a : "that");
    else if (strstr(e, "Relaying denied"))
        snprintf(out, n, "%s is outside @%s. This server only delivers mail inside its own domain.", a[0] ? a : "That address",
                 g_domain);
    else if (strstr(e, "size exceeds") || strstr(e, "TOOBIG"))
        snprintf(out, n, "The message is too large for the mail server.");
    else {
        while (isdigit((unsigned char)*e) || *e == '.' || (*e == ' ' && isdigit((unsigned char)e[1]))) e++;
        while (*e == ' ' || *e == '-') e++;
        if (*e == '[') {
            const char *p = strstr(e, "] ");
            if (p) e = p + 2;
        }
        snprintf(out, n, "%s", e);
    }
    return out;
}

/* ===================== input ===================== */

static void autosave_now(int announce) {
    char err[600], fe[600], hm[16];
    time_t t = time(NULL);
    if (!g_cd || !g_cd->dirty || draft_empty(g_cd)) return;
    strftime(hm, sizeof hm, "%H:%M:%S", localtime(&t));
    if (mb_save_draft(g_cc, g_cd, err, sizeof err) == 0) {
        if (announce) printf("\n   (Draft saved automatically at %s)\n", hm);
    } else if (announce) {
        printf("\n   (Could not save the draft: %s)\n", friendly(err, fe, sizeof fe));
    }
}

/* Wait until a line can be read. While composing, the draft is saved every
 * g_autosave_secs seconds if it has changed. Returns -1 on Ctrl-C (compose). */
static int wait_input(const char *prompt) {
    for (;;) {
        fd_set r;
        struct timeval tv;
        int rc;
        if (g_intr) return -1;
        if (!g_cd) return 0;
        FD_ZERO(&r);
        FD_SET(STDIN_FILENO, &r);
        tv.tv_sec = g_autosave_secs;
        tv.tv_usec = 0;
        rc = select(STDIN_FILENO + 1, &r, NULL, NULL, &tv);
        if (rc > 0) return 0;
        if (rc < 0) {
            if (errno == EINTR) continue; /* g_intr is checked at the top */
            return 0;
        }
        if (g_cd->dirty && !draft_empty(g_cd)) {
            autosave_now(1);
            printf("%s", prompt);
            fflush(stdout);
        }
    }
}

/* Returns 1 with a line (possibly empty), 0 on end of input or Ctrl-C. */
static int read_line(const char *prompt, char *buf, size_t n) {
    printf("%s", prompt);
    fflush(stdout);
    buf[0] = '\0';
    if (wait_input(prompt) < 0) {
        printf("\n");
        return 0;
    }
    if (!fgets(buf, (int)n, stdin)) {
        buf[0] = '\0';
        if (!g_intr) g_eof = 1;
        printf("\n");
        return 0;
    }
    if (!strchr(buf, '\n')) {
        int ch;
        while ((ch = getchar()) != '\n' && ch != EOF) { }
    }
    buf[strcspn(buf, "\r\n")] = '\0';
    return 1;
}

static void read_password(const char *prompt, char *buf, size_t n) {
    struct termios old, nw;
    int tty = isatty(STDIN_FILENO);
    if (tty && tcgetattr(STDIN_FILENO, &old) == 0) {
        nw = old;
        nw.c_lflag &= (tcflag_t)~ECHO;
        tcsetattr(STDIN_FILENO, TCSANOW, &nw);
        read_line(prompt, buf, n);
        tcsetattr(STDIN_FILENO, TCSANOW, &old);
        printf("\n");
    } else {
        read_line(prompt, buf, n);
    }
}

static int read_choice(void) {
    char b[32];
    if (!read_line("Choose: ", b, sizeof b)) return 0;
    return b[0] ? atoi(b) : -1;
}

static int confirm(const char *q, int def) {
    char b[16];
    if (!read_line(q, b, sizeof b)) return 0;
    if (!b[0]) return def;
    return b[0] == 'y' || b[0] == 'Y';
}

static void sb_insert(sbuf *b, size_t pos, const char *s) {
    size_t n = strlen(s), old = b->len;
    if (pos > old) pos = old;
    sb_append(b, s, n);
    memmove(b->data + pos + n, b->data + pos, old - pos);
    memcpy(b->data + pos, s, n);
    b->data[b->len] = '\0';
}

/* Message text, inserted into body at *pos, until a line with only ".".
 * Every line marks the draft changed, so auto-save keeps it. 0 ok, -1 closed. */
static int read_body(sbuf *body, size_t *pos) {
    char buf[4096];
    int line_start = 1;
    for (;;) {
        size_t l;
        if (wait_input("") < 0) return -1;
        if (!fgets(buf, sizeof buf, stdin)) {
            if (!g_intr) g_eof = 1;
            return -1;
        }
        l = strlen(buf);
        if (line_start && (!strcmp(buf, ".\n") || !strcmp(buf, ".\r\n") || !strcmp(buf, "."))) return 0;
        if (l >= 2 && buf[l - 2] == '\r') {
            buf[l - 2] = '\n';
            buf[--l] = '\0';
        }
        line_start = l > 0 && buf[l - 1] == '\n';
        sb_insert(body, *pos, buf);
        *pos += l;
        if (g_cd) g_cd->dirty = 1;
    }
}

/* ===================== output helpers ===================== */

static void print_text(const char *s) {
    for (; *s; s++)
        if (*s != '\r') putchar(*s);
}

/* Print s in a column of `width` characters (UTF-8 aware). */
static void print_cell(const char *s, int width) {
    int total = 0, n = 0;
    const char *p;
    for (p = s; *p; p++)
        if (((unsigned char)*p & 0xC0) != 0x80) total++;
    if (total <= width) {
        fputs(s, stdout);
        for (n = total; n < width; n++) putchar(' ');
        return;
    }
    for (p = s; *p; p++) {
        if (((unsigned char)*p & 0xC0) != 0x80) {
            if (n == width - 3) break;
            n++;
        }
        putchar(*p);
    }
    fputs("...", stdout);
}

static void fmt_time(time_t t, const char *raw, const char *fmt, char *out, size_t n) {
    if (t > 0) strftime(out, n, fmt, localtime(&t));
    else snprintf(out, n, "%.24s", raw);
}

static void fmt_size(size_t n, char *out, size_t on) {
    if (n < 1024) snprintf(out, on, "%zu B", n);
    else if (n < 1024 * 1024) snprintf(out, on, "%.1f KB", n / 1024.0);
    else snprintf(out, on, "%.1f MB", n / 1048576.0);
}

/* "Bob <bob@x>" -> "bob@x" (lowercase) */
static void addr_of(const char *s, char *out, size_t n) {
    const char *lt = strchr(s, '<'), *gt;
    if (lt && (gt = strchr(lt, '>')) != NULL) snprintf(out, n, "%.*s", (int)(gt - lt - 1), lt + 1);
    else snprintf(out, n, "%.250s", s);
    while (*out == ' ') memmove(out, out + 1, strlen(out));
    out[strcspn(out, " ")] = '\0';
    str_lower(out);
}

static int is_me(const creds_t *c, const char *addr) {
    char me[200], a[256];
    snprintf(me, sizeof me, "%s@%s", c->user, g_domain);
    addr_of(addr, a, sizeof a);
    return !strcmp(a, me);
}

static const char *guess_type(const char *name) {
    static const char *map[][2] = {
        {"txt", "text/plain"}, {"c", "text/plain"}, {"h", "text/plain"}, {"log", "text/plain"}, {"md", "text/plain"},
        {"csv", "text/csv"}, {"html", "text/html"}, {"htm", "text/html"},
        {"png", "image/png"}, {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"gif", "image/gif"},
        {"bmp", "image/bmp"}, {"webp", "image/webp"}, {"pdf", "application/pdf"},
        {"zip", "application/zip"}, {"gz", "application/gzip"}, {"tar", "application/x-tar"},
        {"json", "application/json"}, {"xml", "application/xml"}, {"mp3", "audio/mpeg"}, {"mp4", "video/mp4"},
        {"doc", "application/msword"}, {"xls", "application/vnd.ms-excel"},
        {"docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {"xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {"pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
    };
    const char *dot = strrchr(name, '.');
    size_t i;
    if (dot)
        for (i = 0; i < sizeof map / sizeof map[0]; i++)
            if (!strcasecmp(dot + 1, map[i][0])) return map[i][1];
    return "application/octet-stream";
}

/* Program files are blocked in both directions, as Outlook does: they are the
 * usual way viruses travel by email. */
static int blocked_type(const char *name) {
    static const char *ext[] = {"exe", "com", "bat", "cmd", "scr", "pif", "msi", "msp", "cpl", "vbs", "vbe",
                                "js",  "jse", "wsf", "wsh", "ps1", "hta", "jar", "reg", "lnk", "inf", "dll"};
    const char *dot = strrchr(name, '.');
    size_t i;
    if (dot)
        for (i = 0; i < sizeof ext / sizeof ext[0]; i++)
            if (!strcasecmp(dot + 1, ext[i])) return 1;
    return 0;
}

static const char *folder_title(const char *folder) {
    if (!strcmp(folder, FOLDER_INBOX)) return "Inbox";
    if (!strcmp(folder, FOLDER_SENT)) return "Sent";
    if (!strcmp(folder, FOLDER_DRAFTS)) return "Drafts";
    if (!strcmp(folder, FOLDER_TRASH)) return "Trash";
    return "Saved on this computer";
}

/* ===================== compose ===================== */

static void on_sigint(int sig) {
    (void)sig;
    g_intr = 1;
}

/* "To [bob@x]: " - Enter keeps the value, "-" clears it. 0 = compose closed. */
static int ask_field(const char *label, char *val, size_t n) {
    char prompt[200], buf[1024];
    if (val[0]) snprintf(prompt, sizeof prompt, "%-8s[%.60s%s]: ", label, val, strlen(val) > 60 ? "..." : "");
    else snprintf(prompt, sizeof prompt, "%-8s: ", label);
    if (!read_line(prompt, buf, sizeof buf)) return 0;
    if (!buf[0]) return 1;
    if (!strcmp(buf, "-")) buf[0] = '\0';
    if (strcmp(buf, val) != 0) {
        snprintf(val, n, "%s", buf);
        g_cd->dirty = 1;
    }
    return 1;
}

static size_t att_total(const draft_t *d) {
    size_t t = 0;
    int i;
    for (i = 0; i < d->natt; i++) t += d->att[i].len;
    return t;
}

/* Returns 0, or -1 if compose was closed (Ctrl-C / end of input). */
static int edit_attachments(draft_t *d) {
    char buf[1024], sz[32];
    int i;
    while (d->natt) {
        printf("Attached:\n");
        for (i = 0; i < d->natt; i++) {
            fmt_size(d->att[i].len, sz, sizeof sz);
            printf("  %d. %s (%s)\n", i + 1, d->att[i].name, sz);
        }
        if (!read_line("Remove attachment # (Enter = keep all): ", buf, sizeof buf)) return -1;
        if (!buf[0]) break;
        i = atoi(buf);
        if (i < 1 || i > d->natt) {
            printf("  No attachment #%s.\n", buf);
            continue;
        }
        printf("  Removed %s\n", d->att[i - 1].name);
        free(d->att[i - 1].data);
        memmove(&d->att[i - 1], &d->att[i], (size_t)(d->natt - i) * sizeof d->att[0]);
        d->natt--;
        d->dirty = 1;
    }
    printf("Attach files: type a file path and press Enter (empty line when done).\n");
    for (;;) {
        struct stat st;
        const char *base;
        size_t len;
        char *data;
        if (!read_line("Attach file: ", buf, sizeof buf)) return -1;
        if (!buf[0]) return 0;
        if (d->natt >= MAX_ATT) {
            printf("  At most %d attachments per message.\n", MAX_ATT);
            continue;
        }
        base = strrchr(buf, '/');
        base = base ? base + 1 : buf;
        if (stat(buf, &st) != 0 || !S_ISREG(st.st_mode) || access(buf, R_OK) != 0) {
            printf("  Cannot attach '%s': no readable file with that name.\n", buf);
            continue;
        }
        if (blocked_type(base)) {
            printf("  Cannot attach '%s': program files are blocked for security.\n", base);
            continue;
        }
        if (att_total(d) + (size_t)st.st_size > MAX_ATT_TOTAL) {
            printf("  Cannot attach '%s': attachments are limited to 10 MB per message.\n", base);
            continue;
        }
        if (!(data = read_file(buf, &len))) {
            printf("  Cannot read '%s'.\n", buf);
            continue;
        }
        snprintf(d->att[d->natt].name, sizeof d->att[d->natt].name, "%.250s", base);
        snprintf(d->att[d->natt].type, sizeof d->att[d->natt].type, "%s", guess_type(base));
        d->att[d->natt].data = (unsigned char *)data;
        d->att[d->natt].len = len;
        d->natt++;
        d->dirty = 1;
        fmt_size(len, buf, sizeof buf);
        printf("  Attached %s (%s)\n", base, buf);
    }
}

/* Write, edit and send a message. The draft is kept in Drafts on the server
 * while it is open (auto-save), so closing the window, Ctrl-C or a network
 * failure never loses it. editing = 1 when reopening a saved draft. */
static void compose(const creds_t *c, draft_t *d, const char *title, int editing) {
    struct sigaction sa, old;
    char buf[64], err[600], fe[600];
    size_t pos = 0;
    int nrcpt, saved;

    g_cc = c;
    g_cd = d;
    g_intr = 0;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint; /* no SA_RESTART: Ctrl-C interrupts the wait for input */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, &old);

    printf("\n---------------- %s ----------------\n", title);
    printf("Separate several addresses with commas (name@%s).\n", g_domain);
    if (editing || d->to[0] || d->subject[0]) printf("Press Enter to keep a value shown in [brackets], or type '-' to clear it.\n");
    printf("Your work is saved to Drafts automatically; press Ctrl-C to close and keep it.\n");
    if (!ask_field("To", d->to, sizeof d->to) || !ask_field("Cc", d->cc, sizeof d->cc) ||
        !ask_field("Bcc", d->bcc, sizeof d->bcc) || !ask_field("Subject", d->subject, sizeof d->subject))
        goto closed;

    if (editing && d->body.len) {
        printf("Current message text:\n" LINE "\n");
        print_text(d->body.data);
        printf("\n" LINE "\n");
        if (!read_line("Text: [k] Keep  [t] Add at the top  [e] Add at the end  [r] Rewrite  (Enter = keep): ", buf, sizeof buf))
            goto closed;
        switch (tolower((unsigned char)buf[0])) {
        case 't': pos = 0; break;
        case 'e': pos = d->body.len; break;
        case 'r':
            sb_clear(&d->body);
            d->dirty = 1;
            pos = 0;
            break;
        default: pos = (size_t)-1;
        }
        if (pos != (size_t)-1) {
            printf("Type your text (end with a line containing only a single '.'):\n");
            if (read_body(&d->body, &pos) < 0) goto closed;
        }
    } else {
        printf("Message (end with a line containing only a single '.'):\n");
        if (read_body(&d->body, &pos) < 0) goto closed;
    }
    if (edit_attachments(d) < 0) goto closed;

    for (;;) {
        if (!read_line("\n[s] Send  [d] Save as draft and close  [x] Discard   (Enter = send): ", buf, sizeof buf)) goto closed;
        switch (tolower((unsigned char)buf[0])) {
        case '\0':
        case 's':
            printf("Sending...\n");
            if (mb_send(c, d, &nrcpt, &saved, err, sizeof err) == 0) {
                printf("Message sent to %d recipient%s.\n", nrcpt, nrcpt == 1 ? "" : "s");
                if (!saved) printf("Note: the message was sent, but a copy could not be put in Sent.\n");
                goto out;
            }
            printf("\n*** Not sent: %s\n", friendly(err, fe, sizeof fe));
            d->dirty = 1;
            autosave_now(0);
            printf("Your message is kept in Drafts. Open it from Drafts to fix it and send it again.\n");
            goto out;
        case 'd':
            d->dirty = 1;
            if (mb_save_draft(c, d, err, sizeof err) == 0) printf("Saved in Drafts.\n");
            else printf("Could not save the draft: %s\n", friendly(err, fe, sizeof fe));
            goto out;
        case 'x':
            if (!confirm("Discard this message? (y/n) [n]: ", 0)) break;
            if (mb_discard_draft(c, d, err, sizeof err) == 0) printf("Message discarded.\n");
            else printf("Could not remove the draft: %s\n", friendly(err, fe, sizeof fe));
            goto out;
        default:
            printf("Please type s, d or x.\n");
        }
    }

closed: /* Ctrl-C or end of input: keep the work in Drafts, like closing a compose window */
    g_intr = 0;
    if (!draft_empty(d)) {
        if (d->dirty || !d->uid[0]) {
            d->dirty = 1;
            if (mb_save_draft(c, d, err, sizeof err) != 0) {
                printf("\nCompose closed, but the draft could not be saved: %s\n", friendly(err, fe, sizeof fe));
                goto out;
            }
        }
        printf("\nCompose closed. Your message is saved in Drafts.\n");
    } else {
        printf("\nCompose closed.\n");
    }
out:
    sigaction(SIGINT, &old, NULL);
    g_intr = 0;
    g_cd = NULL;
    g_cc = NULL;
}

/* ===================== reading ===================== */

typedef struct {
    summary_t *s;
    char *raw;
    size_t len;
    mime_msg mm;
    char from[512], to[2048], cc[2048], bcc[1024], subj[1024], date[128], replyto[512];
    char msgid[256], refs[2048];
} opened_t;

static int open_msg(const creds_t *c, summary_t *s, int peek, opened_t *o, char *err, size_t en) {
    memset(o, 0, sizeof *o);
    o->s = s;
    if (!(o->raw = mb_load(c, s->folder, s->id, peek, &o->len, err, en))) return -1;
    mime_header_decoded(o->raw, o->len, "From", o->from, sizeof o->from);
    mime_header_decoded(o->raw, o->len, "To", o->to, sizeof o->to);
    mime_header_decoded(o->raw, o->len, "Cc", o->cc, sizeof o->cc);
    mime_header_decoded(o->raw, o->len, "Bcc", o->bcc, sizeof o->bcc);
    mime_header_decoded(o->raw, o->len, "Subject", o->subj, sizeof o->subj);
    mime_header_decoded(o->raw, o->len, "Reply-To", o->replyto, sizeof o->replyto);
    mime_header(o->raw, o->len, "Date", o->date, sizeof o->date);
    mime_header(o->raw, o->len, "Message-ID", o->msgid, sizeof o->msgid);
    mime_header(o->raw, o->len, "References", o->refs, sizeof o->refs);
    mime_parse(&o->mm, o->raw, o->len);
    return 0;
}

static void close_msg(opened_t *o) {
    if (o->raw) mime_free(&o->mm);
    free(o->raw);
    o->raw = NULL;
}

static void save_attachment(const creds_t *c, const mime_att *a, char *saved_path, size_t sn) {
    char dir[700], name[256], path[1100], sz[32];
    const char *dot;
    size_t i;
    int k;
    if (saved_path) saved_path[0] = '\0';
    if (blocked_type(a->name)) {
        printf("%s was not saved: program files are blocked for security.\n", a->name);
        return;
    }
    snprintf(dir, sizeof dir, "%s/%s", g_dldir, c->user);
    if (mkdir_p(dir) != 0) {
        printf("Cannot create the folder %s\n", dir);
        return;
    }
    /* never trust the sender's file name: no paths, no hidden files */
    snprintf(name, sizeof name, "%s", a->name);
    for (i = 0; name[i]; i++)
        if (name[i] == '/' || name[i] == '\\' || (unsigned char)name[i] < 32) name[i] = '_';
    if (name[0] == '.' || !name[0]) name[0] = '_';
    snprintf(path, sizeof path, "%s/%s", dir, name);
    dot = strrchr(name, '.');
    for (k = 1; access(path, F_OK) == 0 && k < 1000; k++) { /* never overwrite an existing file */
        if (dot) snprintf(path, sizeof path, "%s/%.*s(%d)%s", dir, (int)(dot - name), name, k, dot);
        else snprintf(path, sizeof path, "%s/%s(%d)", dir, name, k);
    }
    if (write_file_atomic(path, a->data, a->len) != 0) {
        printf("Could not write %s\n", path);
        return;
    }
    fmt_size(a->len, sz, sizeof sz);
    printf("Saved %s (%s)\n", path, sz);
    if (saved_path) snprintf(saved_path, sn, "%s", path);
}

/* Split an address list on commas outside quotes, adding each address not yet
 * in `seen` and not my own. */
static void add_recipients(const creds_t *c, const char *list, sbuf *out, sbuf *seen) {
    char tok[600], a[256], key[260];
    const char *p = list;
    while (*p) {
        size_t o = 0;
        int q = 0;
        for (; *p && (q || *p != ','); p++) {
            if (*p == '"') q = !q;
            if (o + 1 < sizeof tok) tok[o++] = *p;
        }
        tok[o] = '\0';
        if (*p == ',') p++;
        addr_of(tok, a, sizeof a);
        if (!a[0] || !strchr(a, '@') || is_me(c, a)) continue;
        snprintf(key, sizeof key, ",%s,", a);
        if (seen->data && strstr(seen->data, key)) continue;
        sb_puts(seen, key);
        if (out->len) sb_puts(out, ", ");
        sb_puts(out, a);
    }
}

/* References = the original's References + its Message-ID. If that grows too
 * long, keep the first ID (start of the conversation) and the newest ones. */
static void build_refs(const char *refs, const char *msgid, char *out, size_t n) {
    const char *ids[64];
    size_t lens[64], used;
    int k = 0, i, start;
    const char *p;
    sbuf all;
    sb_init(&all);
    sb_puts(&all, refs);
    sb_puts(&all, " ");
    sb_puts(&all, msgid);
    for (p = all.data; k < 64 && (p = strchr(p, '<')) != NULL;) {
        const char *e = strchr(p, '>');
        if (!e) break;
        ids[k] = p;
        lens[k++] = (size_t)(e - p + 1);
        p = e + 1;
    }
    out[0] = '\0';
    if (!k) {
        sb_free(&all);
        return;
    }
    used = lens[0] + 1;
    for (start = k; start > 1 && used + lens[start - 1] + 1 < n - 1 && used + lens[start - 1] < 900; start--)
        used += lens[start - 1] + 1;
    snprintf(out, n, "%.*s", (int)lens[0], ids[0]);
    for (i = start; i < k; i++) {
        size_t l = strlen(out);
        snprintf(out + l, n - l, " %.*s", (int)lens[i], ids[i]);
    }
    sb_free(&all);
}

/* Reply ('r'), Reply all ('a') or Forward ('f') to an opened message. */
static void respond(const creds_t *c, opened_t *o, int how) {
    draft_t d;
    sbuf to, cc, seen;
    const char *s = o->subj;
    int i;

    draft_init(&d);
    sb_init(&to);
    sb_init(&cc);
    sb_init(&seen);
    while (!strncasecmp(s, "Re:", 3) || !strncasecmp(s, "Fw:", 3) || !strncasecmp(s, "Fwd:", 4)) {
        s += s[2] == ':' ? 3 : 4;
        while (*s == ' ') s++;
    }
    snprintf(d.subject, sizeof d.subject, "%s %.480s", how == 'f' ? "Fw:" : "Re:", s);

    if (how == 'f') {
        for (i = 0; i < o->mm.natt && d.natt < MAX_ATT; i++) { /* forward keeps the attachments */
            mime_att *a = &d.att[d.natt];
            *a = o->mm.att[i];
            a->data = malloc(a->len ? a->len : 1);
            if (!a->data) break;
            memcpy(a->data, o->mm.att[i].data, a->len);
            d.natt++;
        }
    } else {
        if (is_me(c, o->from)) { /* replying to my own message: write to its recipients again */
            add_recipients(c, o->to, &to, &seen);
            if (how == 'a') add_recipients(c, o->cc, &cc, &seen);
        } else {
            add_recipients(c, o->replyto[0] ? o->replyto : o->from, &to, &seen);
            if (how == 'a') {
                add_recipients(c, o->to, &to, &seen);
                add_recipients(c, o->cc, &cc, &seen);
            }
        }
        if (!to.len && !cc.len) snprintf(d.to, sizeof d.to, "%s@%s", c->user, g_domain);
        else snprintf(d.to, sizeof d.to, "%s", to.len ? to.data : "");
        snprintf(d.cc, sizeof d.cc, "%s", cc.len ? cc.data : "");
        /* threading headers: this reply belongs to the original's conversation */
        snprintf(d.in_reply_to, sizeof d.in_reply_to, "%s", o->msgid);
        build_refs(o->refs, o->msgid, d.references, sizeof d.references);
        if (strcmp(o->s->folder, FOLDER_LOCAL) != 0) {
            snprintf(d.reply_folder, sizeof d.reply_folder, "%s", o->s->folder);
            snprintf(d.reply_uid, sizeof d.reply_uid, "%s", o->s->id);
        }
    }

    /* the original goes below the new text, Outlook style */
    sb_printf(&d.body, "\n\n-----Original Message-----\nFrom: %s\nSent: %s\nTo: %s\n", o->from, o->date, o->to);
    if (o->cc[0]) sb_printf(&d.body, "Cc: %s\n", o->cc);
    sb_printf(&d.body, "Subject: %s\n\n", o->subj);
    for (s = o->mm.text; *s; s++)
        if (*s != '\r') sb_append(&d.body, s, 1);

    compose(c, &d, how == 'f' ? "Forward" : how == 'a' ? "Reply all" : "Reply", 0);
    draft_free(&d);
    sb_free(&to);
    sb_free(&cc);
    sb_free(&seen);
}

enum { VIEW_MAIL, VIEW_LOCAL, VIEW_DRAFT, VIEW_TRASH };

typedef struct { int msg, att; } attref;

static const char *origin_name(int origin) {
    return origin == ORIGIN_SENT ? "Sent" : origin == ORIGIN_DRAFTS ? "Drafts" : "Inbox";
}

/* Show one message or a whole conversation (oldest first) and offer the
 * actions that fit the folder. */
static void show_messages(const creds_t *c, const char *home, summary_t **list, int n, int view) {
    opened_t *o = calloc((size_t)n, sizeof *o);
    attref refs[MIME_MAX_ATT * 8];
    char err[600], fe[600], buf[64], when[64], sz[32], path[1100];
    int i, j, nref = 0, nok = 0, done = 0;

    if (!o) return;
    for (i = 0; i < n; i++) {
        /* reading an unread Inbox message marks it read on the server (IMAP BODY[]) */
        int peek = !(view == VIEW_MAIL && !strcmp(list[i]->folder, FOLDER_INBOX) && !list[i]->seen);
        if (open_msg(c, list[i], peek, &o[i], err, sizeof err) != 0) printf("Cannot open a message: %s\n", friendly(err, fe, sizeof fe));
        else nok++;
    }
    if (!nok) {
        free(o);
        return;
    }

    printf("\n" DLINE "\n");
    if (n > 1) printf("Conversation: %s   (%d messages, oldest first)\n" DLINE "\n", o[n - 1].subj[0] ? o[n - 1].subj : "(no subject)", n);
    for (i = 0; i < n; i++) {
        if (!o[i].raw) continue;
        if (n > 1) printf("--- [%d] %s ", i + 1, folder_title(list[i]->folder));
        if (n > 1) printf("%.*s\n", (int)(60 - strlen(folder_title(list[i]->folder))), LINE);
        printf("From    : %s\n", o[i].from);
        printf("To      : %s\n", o[i].to);
        if (o[i].cc[0]) printf("Cc      : %s\n", o[i].cc);
        if (o[i].bcc[0]) printf("Bcc     : %s\n", o[i].bcc);
        fmt_time(list[i]->when, o[i].date, "%a %d %b %Y %H:%M", when, sizeof when);
        printf("Date    : %s\n", when);
        if (n == 1 || i == 0) printf("Subject : %s\n", o[i].subj[0] ? o[i].subj : "(no subject)");
        if (view == VIEW_TRASH) printf("Deleted from: %s\n", origin_name(list[i]->origin));
        for (j = 0; j < o[i].mm.natt && nref < (int)(sizeof refs / sizeof refs[0]); j++) {
            refs[nref].msg = i;
            refs[nref].att = j;
            nref++;
            fmt_size(o[i].mm.att[j].len, sz, sizeof sz);
            printf("%s %d. %s  (%s)\n", j ? "           " : "Attachment:", nref, o[i].mm.att[j].name, sz);
        }
        printf(LINE "\n");
        print_text(o[i].mm.text);
        if (o[i].mm.text[0] && o[i].mm.text[strlen(o[i].mm.text) - 1] != '\n') printf("\n");
    }
    printf(LINE "\n");

    while (!done && !g_eof) {
        int k = n - 1, want;
        char act;
        if (view == VIEW_MAIL || view == VIEW_LOCAL)
            printf("\n[r] Reply  [a] Reply all  [f] Forward  %s%s[v] View source  %s[d] Delete  [b] Back\n",
                   nref ? "[s] Save attachment  " : "", nref ? "[o] Open attachment  " : "",
                   view == VIEW_MAIL ? "[u] Mark unread  " : "");
        else if (view == VIEW_DRAFT)
            printf("\n[e] Edit and send  %s[v] View source  [d] Delete  [b] Back\n", nref ? "[s] Save attachment  " : "");
        else
            printf("\n[r] Restore  [p] Delete permanently  %s[v] View source  [b] Back\n", nref ? "[s] Save attachment  " : "");
        if (n > 1) printf("Add a message number to choose an earlier message, e.g. 'r 1' (default: the latest, [%d]).\n", n);
        if (!read_line("Action: ", buf, sizeof buf) || !buf[0]) break;
        act = (char)tolower((unsigned char)buf[0]);
        want = atoi(buf + 1);
        if (want >= 1 && want <= n) k = want - 1;
        else if (want) {
            printf("There is no message [%d].\n", want);
            continue;
        }
        while (k > 0 && !o[k].raw) k--;
        if (!o[k].raw) break;

        if (act == 'b') break;
        if (act == 'v') {
            printf("\n----- message source as stored (%zu bytes) -----\n", o[k].len);
            print_text(o[k].raw);
            printf("\n----- end of message source -----\n");
        } else if (act == 's' || act == 'o') {
            int a = 0;
            if (!nref) {
                printf("There are no attachments.\n");
                continue;
            }
            if (nref > 1) {
                if (!read_line(act == 's' ? "Attachment number to save (a = all): " : "Attachment number to open: ", buf, sizeof buf))
                    break;
                if (act == 's' && tolower((unsigned char)buf[0]) == 'a') {
                    for (j = 0; j < nref; j++) save_attachment(c, &o[refs[j].msg].mm.att[refs[j].att], NULL, 0);
                    continue;
                }
                a = atoi(buf) - 1;
                if (a < 0 || a >= nref) {
                    printf("No attachment #%s.\n", buf);
                    continue;
                }
            }
            {
                mime_att *at = &o[refs[a].msg].mm.att[refs[a].att];
                if (act == 'o' && !strncasecmp(at->type, "text/", 5) && at->len < 200000) {
                    printf("\n----- %s -----\n%.*s\n----- end of %s -----\n", at->name, (int)at->len, (const char *)at->data, at->name);
                } else {
                    save_attachment(c, at, path, sizeof path);
                    if (act == 'o' && path[0]) printf("Open it with the program for %s files.\n", at->type);
                }
            }
        } else if ((view == VIEW_MAIL || view == VIEW_LOCAL) && (act == 'r' || act == 'a' || act == 'f')) {
            respond(c, &o[k], act);
            done = 1;
        } else if (view == VIEW_MAIL && act == 'u') {
            sbuf set;
            sb_init(&set);
            for (i = 0; i < n; i++)
                if (o[i].raw && !strcmp(list[i]->folder, FOLDER_INBOX) && (want == 0 || i == k))
                    sb_printf(&set, "%s%s", set.len ? "," : "", list[i]->id);
            if (!set.len) printf("Only received messages can be marked unread.\n");
            else if (mb_set_seen(c, FOLDER_INBOX, set.data, 0, err, sizeof err) == 0) {
                printf("Marked as unread.\n");
                done = 1;
            } else printf("Failed: %s\n", friendly(err, fe, sizeof fe));
            sb_free(&set);
        } else if ((view == VIEW_MAIL || view == VIEW_DRAFT) && act == 'd') {
            /* Like Outlook, deleting a conversation removes its messages from the
             * folder being viewed only; copies in other folders stay. */
            int all = view == VIEW_MAIL && n > 1 && want == 0, moved = 0, inhome = 0;
            char q[200];
            for (i = 0; i < n; i++)
                if (o[i].raw && !strcmp(list[i]->folder, home)) inhome++;
            snprintf(q, sizeof q, "Delete this conversation from %s? %d message%s will go to Trash. (y/n) [y]: ",
                     folder_title(home), inhome, inhome == 1 ? "" : "s");
            if (all && !confirm(q, 1)) {
                printf("Nothing deleted. Type 'd <number>' to delete one message.\n");
                continue;
            }
            for (i = 0; i < n; i++) {
                if (!o[i].raw || (all ? strcmp(list[i]->folder, home) != 0 : i != k)) continue;
                if (mb_trash(c, list[i]->folder, list[i]->id, err, sizeof err) == 0) moved++;
                else printf("Could not delete: %s\n", friendly(err, fe, sizeof fe));
            }
            if (moved) printf("Moved %d message%s to Trash.\n", moved, moved == 1 ? "" : "s");
            done = 1;
        } else if (view == VIEW_LOCAL && act == 'd') {
            if (!confirm("Delete this copy from this computer? It cannot be restored. (y/n) [n]: ", 0)) continue;
            if (mb_delete_local(c, list[k]->id, err, sizeof err) == 0) printf("Deleted from this computer.\n");
            else printf("Could not delete: %s\n", friendly(err, fe, sizeof fe));
            done = 1;
        } else if (view == VIEW_DRAFT && act == 'e') {
            draft_t d;
            draft_init(&d);
            draft_from_message(&d, o[k].raw, o[k].len);
            snprintf(d.uid, sizeof d.uid, "%s", list[k]->id);
            compose(c, &d, "Edit draft", 1);
            draft_free(&d);
            done = 1;
        } else if (view == VIEW_TRASH && act == 'r') {
            char dest[32];
            if (mb_restore(c, list[k]->id, dest, sizeof dest, err, sizeof err) == 0) printf("Restored to %s.\n", folder_title(dest));
            else printf("Could not restore: %s\n", friendly(err, fe, sizeof fe));
            done = 1;
        } else if (view == VIEW_TRASH && act == 'p') {
            if (!confirm("Delete permanently? This cannot be undone. (y/n) [n]: ", 0)) continue;
            if (mb_purge(c, FOLDER_TRASH, list[k]->id, err, sizeof err) == 0) printf("Deleted permanently.\n");
            else printf("Could not delete: %s\n", friendly(err, fe, sizeof fe));
            done = 1;
        } else {
            printf("Unknown action.\n");
        }
    }
    for (i = 0; i < n; i++) close_msg(&o[i]);
    free(o);
}

/* ===================== folders ===================== */

static void print_row_head(const char *who) {
    printf("  #  St @  %-24s  %-36s  %s\n", who, "Subject", "Date");
}

static void print_row(int num, char status, int attach, const char *who, const char *subj, int count, const summary_t *s) {
    char d[32], sub[300];
    fmt_time(s->when, s->date, "%d %b %H:%M", d, sizeof d);
    if (count > 1) snprintf(sub, sizeof sub, "(%d) %.250s", count, subj[0] ? subj : "(no subject)");
    else snprintf(sub, sizeof sub, "%.250s", subj[0] ? subj : "(no subject)");
    printf("%3d  %c  %c  ", num, status, attach ? '@' : ' ');
    print_cell(who, 24);
    printf("  ");
    print_cell(sub, 36);
    printf("  %s\n", d);
}

typedef struct { int thread, latest, unread, count, attach; } conv_t;

/* How deep in its conversation a message is: a reply lists every earlier
 * message in References, so it always has more entries than what it answers. */
static int depth(const summary_t *s) {
    int d = 0;
    const char *p;
    for (p = s->references; *p; p++)
        if (*p == '<') d++;
    return d ? d : s->in_reply_to[0] != '\0';
}

/* Order by Date; messages sent in the same second are ordered by depth. */
static int cmp_time(const summary_t *a, const summary_t *b) {
    if (a->when != b->when) return a->when < b->when ? -1 : 1;
    return depth(a) - depth(b);
}

static summary_t *g_sort_all;
static int cmp_conv(const void *a, const void *b) { /* newest conversation first */
    int x = ((const conv_t *)a)->latest, y = ((const conv_t *)b)->latest;
    time_t tx = g_sort_all[x].when, ty = g_sort_all[y].when;
    if (tx != ty) return tx < ty ? 1 : -1;
    return x - y; /* same second: the folder lists newer arrivals (higher UID) first */
}

static int cmp_when_asc(const void *a, const void *b) {
    return cmp_time(*(summary_t *const *)a, *(summary_t *const *)b);
}

/* Messages of one conversation across Inbox and Sent, oldest first. A
 * message sent to myself is in both folders; it is shown once. */
static int conversation_members(summary_t *all, int na, int thread, summary_t **out) {
    int i, j, n = 0;
    for (i = 0; i < na; i++) {
        int dup = 0;
        if (all[i].thread != thread) continue;
        for (j = 0; j < n && all[i].msgid[0]; j++)
            if (!strcmp(out[j]->msgid, all[i].msgid)) {
                dup = 1;
                if (!strcmp(all[i].folder, FOLDER_INBOX)) out[j] = &all[i]; /* prefer the received copy */
            }
        if (!dup) out[n++] = &all[i];
    }
    qsort(out, (size_t)n, sizeof *out, cmp_when_asc);
    return n;
}

/* Inbox and Sent, grouped into conversations like Outlook's conversation view. */
static void conversation_folder(const creds_t *c, const char *folder) {
    char err[600], fe[600], buf[32];
    int sent = !strcmp(folder, FOLDER_SENT);
    for (;;) {
        summary_t *in = NULL, *out = NULL, *all, **members;
        conv_t *conv;
        int nin = 0, nout = 0, na, nc = 0, i, j, k, unread = 0;

        if (mb_list(c, FOLDER_INBOX, &in, &nin, err, sizeof err) != 0 ||
            mb_list(c, FOLDER_SENT, &out, &nout, err, sizeof err) != 0) {
            printf("Cannot open %s: %s\n", folder_title(folder), friendly(err, fe, sizeof fe));
            free(in);
            free(out);
            return;
        }
        na = nin + nout;
        all = malloc((size_t)(na ? na : 1) * sizeof *all);
        conv = calloc((size_t)(na ? na : 1), sizeof *conv);
        members = malloc((size_t)(na ? na : 1) * sizeof *members);
        if (!all || !conv || !members) {
            free(in), free(out), free(all), free(conv), free(members);
            return;
        }
        if (nin) memcpy(all, in, (size_t)nin * sizeof *all);
        if (nout) memcpy(all + nin, out, (size_t)nout * sizeof *all);
        free(in);
        free(out);
        thread_assign(all, na);

        for (i = 0; i < na; i++) { /* one row per conversation that has mail in this folder */
            if (strcmp(all[i].folder, folder) != 0) continue;
            for (j = 0; j < nc && conv[j].thread != all[i].thread; j++) { }
            if (j == nc) {
                conv[nc].thread = all[i].thread;
                conv[nc].latest = i;
                nc++;
            }
            if (cmp_time(&all[i], &all[conv[j].latest]) > 0) conv[j].latest = i;
            if (!all[i].seen) conv[j].unread++;
            if (all[i].attach) conv[j].attach = 1;
        }
        for (j = 0; j < nc; j++) {
            conv[j].count = conversation_members(all, na, conv[j].thread, members);
            if (conv[j].unread) unread++;
        }
        g_sort_all = all;
        if (nc) qsort(conv, (size_t)nc, sizeof *conv, cmp_conv);

        printf("\n=========== %s : %d conversation%s", folder_title(folder), nc, nc == 1 ? "" : "s");
        if (unread) printf(", %d unread", unread);
        printf(" ===========\n");
        if (!nc) {
            printf("No messages.\n");
        } else {
            print_row_head(sent ? "To" : "From");
            for (j = 0; j < nc; j++) {
                summary_t *s = &all[conv[j].latest];
                print_row(j + 1, conv[j].unread ? 'N' : s->answered ? 'R' : ' ', conv[j].attach, sent ? s->to : s->from,
                          s->subject, conv[j].count, s);
            }
            printf("(N = unread, R = replied, @ = attachment, (3) = messages in the conversation)\n");
        }
        if (!nc || !read_line("Open # (Enter = back): ", buf, sizeof buf) || !buf[0]) {
            free(all), free(conv), free(members);
            return;
        }
        k = atoi(buf);
        if (k < 1 || k > nc) printf("No conversation #%s.\n", buf);
        else show_messages(c, folder, members, conversation_members(all, na, conv[k - 1].thread, members), VIEW_MAIL);
        free(all), free(conv), free(members);
        if (g_eof) return;
    }
}

/* Drafts, Trash and the copies saved on this computer: a simple list. */
static void list_folder(const creds_t *c, const char *folder) {
    char err[600], fe[600], buf[32], q[160];
    int view = !strcmp(folder, FOLDER_DRAFTS) ? VIEW_DRAFT : !strcmp(folder, FOLDER_TRASH) ? VIEW_TRASH : VIEW_LOCAL;
    for (;;) {
        summary_t *list, *one;
        int n, i, k;
        if (mb_list(c, folder, &list, &n, err, sizeof err) != 0) {
            printf("Cannot open %s: %s\n", folder_title(folder), friendly(err, fe, sizeof fe));
            return;
        }
        printf("\n=========== %s : %d message%s ===========\n", folder_title(folder), n, n == 1 ? "" : "s");
        if (view == VIEW_LOCAL) {
            printf("(Downloaded copies stored on this computer, readable without the server.)\n");
        }
        if (view == VIEW_TRASH) printf("(Deleted messages stay here until you delete them permanently or empty Trash.)\n");
        if (!n) {
            printf("No messages.\n");
            free(list);
            return;
        }
        print_row_head(view == VIEW_DRAFT ? "To" : "From");
        for (i = 0; i < n; i++) {
            char who[300];
            if (view == VIEW_TRASH) snprintf(who, sizeof who, "%.200s", list[i].from);
            else snprintf(who, sizeof who, "%.200s", view == VIEW_DRAFT ? (list[i].to[0] ? list[i].to : "(no recipient)") : list[i].from);
            print_row(i + 1, view == VIEW_TRASH ? origin_name(list[i].origin)[0] : list[i].seen ? ' ' : 'N', list[i].attach, who,
                      list[i].subject, 1, &list[i]);
        }
        if (view == VIEW_TRASH) printf("(St = folder it was deleted from: I = Inbox, S = Sent, D = Drafts)\n");
        snprintf(q, sizeof q, "Open #%s (Enter = back): ", view == VIEW_TRASH ? ", [e] Empty Trash" : "");
        if (!read_line(q, buf, sizeof buf) || !buf[0]) {
            free(list);
            return;
        }
        if (view == VIEW_TRASH && tolower((unsigned char)buf[0]) == 'e') {
            snprintf(q, sizeof q, "Permanently delete all %d message%s in Trash? This cannot be undone. (y/n) [n]: ", n,
                     n == 1 ? "" : "s");
            if (confirm(q, 0)) {
                if (mb_purge(c, FOLDER_TRASH, "1:*", err, sizeof err) == 0) printf("Trash is empty.\n");
                else printf("Could not empty Trash: %s\n", friendly(err, fe, sizeof fe));
            }
        } else {
            k = atoi(buf);
            if (k < 1 || k > n) printf("No message #%s.\n", buf);
            else {
                one = &list[k - 1];
                show_messages(c, folder, &one, 1, view);
            }
        }
        free(list);
        if (g_eof) return;
    }
}

/* ===================== download (POP3) ===================== */

static void download_inbox(const creds_t *c) {
    char dir[700], err[600], fe[600];
    int keep, dl, del, total;
    local_dir(c->user, dir, sizeof dir);
    printf("\n----- Download Inbox to this computer -----\n");
    printf("New Inbox messages are copied to this computer so you can read them offline.\n");
    keep = confirm("Keep the messages on the server as well? (y/n) [y]: ", 1);
    if (pop3_download(c->user, c->pass, dir, keep, &dl, &del, &total, err, sizeof err) != 0) {
        printf("Download failed: %s\n", friendly(err, fe, sizeof fe));
        return;
    }
    printf("\nDownloaded %d new message%s (%d in the Inbox).\n", dl, dl == 1 ? "" : "s", total);
    if (!keep && del) printf("%d message%s removed from the server; they are now only on this computer.\n", del, del == 1 ? "" : "s");
    printf("Open 'Saved on this computer' to read them.\n");
}

/* ===================== menus ===================== */

static void user_menu(const creds_t *c) {
    long last_uidnext = -1;
    int choice = -1;
    do {
        mb_status_t st;
        char err[600], fe[600], cnt[32];
        draft_t d;
        /* Folder counters come from the server each time (IMAP STATUS), so
         * changes made on another device show up here too. */
        int have = mb_status(c, &st, err, sizeof err) == 0;
        printf("\n================ Inlook Mail : %s@%s ================\n", c->user, g_domain);
        if (!have) printf("(Cannot reach the mail server: %s)\n", friendly(err, fe, sizeof fe));
        if (have && last_uidnext > 0 && st.inbox_uidnext > last_uidnext)
            printf(">>> New mail has arrived in your Inbox.\n");
        if (have) last_uidnext = st.inbox_uidnext;
        printf("1. New email\n");
        if (have && st.inbox_unseen > 0) snprintf(cnt, sizeof cnt, "(%ld unread)", st.inbox_unseen);
        else cnt[0] = '\0';
        printf("2. Inbox      %s\n", cnt);
        printf("3. Sent\n");
        if (have && st.drafts > 0) snprintf(cnt, sizeof cnt, "(%ld)", st.drafts);
        else cnt[0] = '\0';
        printf("4. Drafts     %s\n", cnt);
        if (have && st.trash > 0) snprintf(cnt, sizeof cnt, "(%ld)", st.trash);
        else cnt[0] = '\0';
        printf("5. Trash      %s\n", cnt);
        printf("6. Saved on this computer\n");
        printf("7. Download Inbox to this computer\n");
        printf("0. Sign out\n");
        printf("(Press Enter to check for new mail)\n");
        choice = read_choice();
        switch (choice) {
        case 1:
            draft_init(&d);
            compose(c, &d, "New email", 0);
            draft_free(&d);
            break;
        case 2: conversation_folder(c, FOLDER_INBOX); break;
        case 3: conversation_folder(c, FOLDER_SENT); break;
        case 4: list_folder(c, FOLDER_DRAFTS); break;
        case 5: list_folder(c, FOLDER_TRASH); break;
        case 6: list_folder(c, FOLDER_LOCAL); break;
        case 7: download_inbox(c); break;
        case 0: printf("Signed out.\n"); break;
        case -1: break;
        default: printf("Invalid choice.\n");
        }
    } while (choice != 0 && !g_eof);
}

static void register_user(void) {
    char u[64], p[128], p2[128], err[600], fe[600];
    int rc;
    printf("\n----- Create an account -----\n");
    if (!read_line("Choose a username (a-z, 0-9, . _ -): ", u, sizeof u)) return;
    str_lower(u);
    if (!valid_username(u)) {
        printf("Invalid username. Use 1-31 characters: a-z, 0-9, '.', '_' or '-', starting with a letter or digit.\n");
        return;
    }
    read_password("Choose a password: ", p, sizeof p);
    read_password("Confirm password: ", p2, sizeof p2);
    if (!p[0] || strcmp(p, p2) != 0) {
        printf("The password is empty or does not match.\n");
        return;
    }
    if (strpbrk(p, "\"\\")) {
        printf("The password must not contain quotes or backslashes.\n");
        return;
    }
    rc = mb_register(u, p, err, sizeof err);
    if (rc == 1) printf("Account created: %s@%s\n", u, g_domain);
    else printf("Could not create the account: %s\n", friendly(err, fe, sizeof fe));
}

static void login_user(void) {
    creds_t c;
    char err[600], fe[600];
    int rc;
    printf("\n----- Sign in -----\n");
    if (!read_line("Username: ", c.user, sizeof c.user)) return;
    str_lower(c.user);
    c.user[strcspn(c.user, "@")] = '\0'; /* "alice@inlook.test" also works */
    read_password("Password: ", c.pass, sizeof c.pass);
    if (!valid_username(c.user) || !c.pass[0]) {
        printf("Wrong username or password.\n");
        return;
    }
    rc = mb_login(c.user, c.pass, err, sizeof err);
    if (rc != 1) {
        printf("%s\n", rc == 0 ? "Wrong username or password." : friendly(err, fe, sizeof fe));
        return;
    }
    printf("Welcome, %s@%s\n", c.user, g_domain);
    user_menu(&c);
    memset(&c, 0, sizeof c);
}

static void usage(const char *p) {
    fprintf(stderr,
            "Usage: %s [--server HOST] [options]\n"
            "  --server HOST       mail server host/IP      (default 127.0.0.1)\n"
            "  --smtp-port N       (default 2525)\n"
            "  --pop3-port N       (default 1110)\n"
            "  --imap-port N       (default 1143)\n"
            "  --domain D          mail domain              (default inlook.test)\n"
            "  --local DIR         downloaded copies        (default ./localmail)\n"
            "  --downloads DIR     saved attachments        (default ./downloads)\n"
            "  --autosave N        draft auto-save, seconds (default 30)\n"
            "  --trace             show the SMTP/IMAP/POP3 conversation (C: client, S: server)\n",
            p);
}

int main(int argc, char **argv) {
    int i, choice;
    g_log_enabled = 0; /* the protocol trace is for explaining the system: --trace */
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(argv[0]);
            return 0;
        }
        if (!strcmp(a, "--trace")) {
            g_log_enabled = 1;
            continue;
        }
        if (!strcmp(a, "--quiet")) {
            g_log_enabled = 0;
            continue;
        }
        if (!v) {
            usage(argv[0]);
            return 1;
        }
        if (!strcmp(a, "--server")) snprintf(g_server, sizeof g_server, "%s", v);
        else if (!strcmp(a, "--smtp-port")) g_smtp_port = atoi(v);
        else if (!strcmp(a, "--pop3-port")) g_pop3_port = atoi(v);
        else if (!strcmp(a, "--imap-port")) g_imap_port = atoi(v);
        else if (!strcmp(a, "--domain")) snprintf(g_domain, sizeof g_domain, "%s", v);
        else if (!strcmp(a, "--local")) snprintf(g_localdir, sizeof g_localdir, "%s", v);
        else if (!strcmp(a, "--downloads")) snprintf(g_dldir, sizeof g_dldir, "%s", v);
        else if (!strcmp(a, "--autosave")) g_autosave_secs = atoi(v) > 0 ? atoi(v) : 30;
        else {
            usage(argv[0]);
            return 1;
        }
        i++;
    }
    str_lower(g_domain);
    signal(SIGPIPE, SIG_IGN);
    setvbuf(stdin, NULL, _IONBF, 0); /* so waiting for input (auto-save timer) sees typed lines at once */

    printf("====================================================\n");
    printf("   INLOOK MAIL\n");
    printf("   Mail server : %s      Addresses : name@%s\n", g_server, g_domain);
    printf("====================================================\n");

    do {
        printf("\n1. Create an account\n");
        printf("2. Sign in\n");
        printf("0. Exit\n");
        choice = read_choice();
        switch (choice) {
        case 1: register_user(); break;
        case 2: login_user(); break;
        case 0: break;
        case -1: break;
        default: printf("Invalid choice.\n");
        }
    } while (choice != 0 && !g_eof);
    printf("Goodbye.\n");
    return 0;
}
