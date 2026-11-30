/*
 * Inlook mail client - terminal (menu driven).
 *
 * Talks to the Inlook mail server over the network:
 *   SMTP  - send mail (with attachments as MIME)
 *   IMAP  - read the server copy (Inbox, Sent), flags, delete
 *   POP3  - download the Inbox to this machine (local copy)
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <termios.h>
#include <sys/stat.h>

#define MAX_ATT 20
#define MAX_ATT_TOTAL (10 * 1024 * 1024)

char g_server[256] = "127.0.0.1";
int g_smtp_port = 2525, g_pop3_port = 1110, g_imap_port = 1143;
char g_domain[128] = "inlook.test";
char g_localdir[512] = "./localmail";
char g_dldir[512] = "./downloads";

static int g_eof = 0;

/* ===================== input helpers ===================== */

static int read_line(const char *prompt, char *buf, size_t n) {
    printf("%s", prompt);
    fflush(stdout);
    if (!fgets(buf, (int)n, stdin)) {
        buf[0] = '\0';
        g_eof = 1;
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

/* Multi-line text that ends with a line containing only "." */
static void read_body(sbuf *b) {
    char buf[4096];
    int line_start = 1;
    while (fgets(buf, sizeof buf, stdin)) {
        size_t l = strlen(buf);
        if (line_start && (!strcmp(buf, ".\n") || !strcmp(buf, ".\r\n") || !strcmp(buf, "."))) return;
        if (l >= 2 && buf[l - 2] == '\r') {
            buf[l - 2] = '\n';
            buf[--l] = '\0';
        }
        line_start = l > 0 && buf[l - 1] == '\n';
        sb_puts(b, buf);
    }
    g_eof = 1;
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

static void short_date(const char *in, char *out, size_t n) {
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    if (strptime(in, "%a, %d %b %Y %H:%M:%S", &tm) || strptime(in, "%d %b %Y %H:%M:%S", &tm))
        strftime(out, n, "%d %b %H:%M", &tm);
    else
        snprintf(out, n, "%.12s", in);
}

static void fmt_size(size_t n, char *out, size_t on) {
    if (n < 1024) snprintf(out, on, "%zu B", n);
    else if (n < 1024 * 1024) snprintf(out, on, "%.1f KB", n / 1024.0);
    else snprintf(out, on, "%.1f MB", n / 1048576.0);
}

static void addr_of(const char *s, char *out, size_t n) {
    const char *lt = strchr(s, '<'), *gt;
    if (lt && (gt = strchr(lt, '>')) != NULL) snprintf(out, n, "%.*s", (int)(gt - lt - 1), lt + 1);
    else snprintf(out, n, "%.250s", s);
}

static const char *folder_title(const char *folder) {
    if (!strcmp(folder, FOLDER_INBOX)) return "Inbox";
    if (!strcmp(folder, FOLDER_SENT)) return "Sent";
    return "Local copies";
}

static const char *guess_type(const char *name) {
    static const char *map[][2] = {
        {"txt", "text/plain"}, {"c", "text/plain"}, {"h", "text/plain"}, {"log", "text/plain"},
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

/* ===================== compose (SMTP) ===================== */

static void compose(const creds_t *c, const char *to0, const char *subj0, const char *quote) {
    char to[1024], cc[1024] = "", bcc[1024] = "", subject[512] = "", err[600], sz[32];
    mime_att atts[MAX_ATT];
    int natt = 0, i, nrcpt, saved;
    size_t total = 0;
    sbuf body;

    sb_init(&body);
    printf("\n---------------- Compose (SMTP %s:%d) ----------------\n", g_server, g_smtp_port);
    printf("Addresses look like name@%s. Separate several with commas.\n", g_domain);
    if (to0) {
        snprintf(to, sizeof to, "%s", to0);
        printf("To      : %s\n", to);
    } else if (!read_line("To      : ", to, sizeof to)) {
        goto out;
    }
    read_line("Cc      : ", cc, sizeof cc);
    read_line("Bcc     : ", bcc, sizeof bcc);
    if (subj0) {
        snprintf(subject, sizeof subject, "%s", subj0);
        printf("Subject : %s\n", subject);
    } else {
        read_line("Subject : ", subject, sizeof subject);
    }
    printf("Body (finish with a line containing only a single '.'):\n");
    read_body(&body);
    if (quote) sb_puts(&body, quote);

    printf("Attachments: enter one file path per line, empty line when done.\n");
    for (;;) {
        char path[1024];
        struct stat st;
        const char *base;
        size_t len;
        char *d;
        if (g_eof || !read_line("Attach file: ", path, sizeof path) || !path[0]) break;
        if (natt >= MAX_ATT) {
            printf("  At most %d attachments per message.\n", MAX_ATT);
            break;
        }
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            printf("  Cannot read '%s' (not a regular file).\n", path);
            continue;
        }
        if (total + (size_t)st.st_size > MAX_ATT_TOTAL) {
            printf("  Not attached: attachments are limited to 10 MB in total.\n");
            continue;
        }
        if (!(d = read_file(path, &len))) {
            printf("  Cannot read '%s'.\n", path);
            continue;
        }
        base = strrchr(path, '/');
        base = base ? base + 1 : path;
        snprintf(atts[natt].name, sizeof atts[natt].name, "%.250s", base);
        snprintf(atts[natt].type, sizeof atts[natt].type, "%s", guess_type(base));
        atts[natt].data = (unsigned char *)d;
        atts[natt].len = len;
        total += len;
        fmt_size(len, sz, sizeof sz);
        printf("  Attached %s (%s, %s)\n", atts[natt].name, atts[natt].type, sz);
        natt++;
    }

    if (!to[0]) {
        printf("Not sent: at least one recipient in To is required.\n");
        goto out;
    }
    if (!confirm("Send this message? (y/n) [y]: ", 1)) {
        printf("Message discarded.\n");
        goto out;
    }
    if (mb_send(c, to, cc, bcc, subject, body.data, atts, natt, &nrcpt, &saved, err, sizeof err) != 0) {
        printf("\n*** NOT SENT: %s\n", err);
        goto out;
    }
    printf("\nSubmission ACK: the server accepted the message for %d recipient(s).\n", nrcpt);
    printf(saved ? "A copy was saved to Sent on the server (IMAP APPEND).\n"
                 : "Warning: the message was sent but could not be saved to Sent.\n");
out:
    for (i = 0; i < natt; i++) free(atts[i].data);
    sb_free(&body);
}

/* ===================== reading ===================== */

static void save_attachment(const creds_t *c, const mime_att *a) {
    char dir[700], name[256], path[1100], sz[32];
    const char *dot;
    size_t i;
    int k;
    snprintf(dir, sizeof dir, "%s/%s", g_dldir, c->user);
    if (mkdir_p(dir) != 0) {
        printf("Cannot create %s\n", dir);
        return;
    }
    snprintf(name, sizeof name, "%s", a->name);
    for (i = 0; name[i]; i++)
        if (name[i] == '/' || name[i] == '\\' || (unsigned char)name[i] < 32) name[i] = '_';
    if (name[0] == '.' || !name[0]) name[0] = '_';
    snprintf(path, sizeof path, "%s/%s", dir, name);
    dot = strrchr(name, '.');
    for (k = 1; access(path, F_OK) == 0 && k < 1000; k++) { /* do not overwrite */
        if (dot) snprintf(path, sizeof path, "%s/%.*s(%d)%s", dir, (int)(dot - name), name, k, dot);
        else snprintf(path, sizeof path, "%s/%s(%d)", dir, name, k);
    }
    if (write_file_atomic(path, a->data, a->len) != 0) {
        printf("Could not write %s\n", path);
        return;
    }
    fmt_size(a->len, sz, sizeof sz);
    printf("Saved %s (%s)\n", path, sz);
}

static void reply(const creds_t *c, const char *from, const char *subject, const char *date, const char *text) {
    char to[256], subj[600];
    const char *p;
    sbuf q;
    addr_of(from, to, sizeof to);
    if (!strncasecmp(subject, "Re:", 3)) snprintf(subj, sizeof subj, "%.590s", subject);
    else snprintf(subj, sizeof subj, "Re: %.590s", subject);
    sb_init(&q);
    sb_printf(&q, "\nOn %s, %s wrote:\n> ", date, from);
    for (p = text; *p; p++) {
        if (*p == '\r') continue;
        sb_append(&q, p, 1);
        if (*p == '\n' && p[1]) sb_puts(&q, "> ");
    }
    sb_puts(&q, "\n");
    compose(c, to, subj, q.data);
    sb_free(&q);
}

/* Show one message; returns 1 if it was deleted. */
static int view_message(const creds_t *c, const char *folder, const char *id) {
    char err[600], from[512], to[2048], cc[2048], subj[1024], date[128], sz[32], buf[32];
    char *raw;
    size_t len;
    mime_msg mm;
    int i, deleted = 0, inbox = !strcmp(folder, FOLDER_INBOX), local = !strcmp(folder, FOLDER_LOCAL);

    if (!(raw = mb_load(c, folder, id, 0, &len, err, sizeof err))) {
        printf("Cannot open message: %s\n", err);
        return 0;
    }
    mime_header_decoded(raw, len, "From", from, sizeof from);
    mime_header_decoded(raw, len, "To", to, sizeof to);
    mime_header_decoded(raw, len, "Cc", cc, sizeof cc);
    mime_header_decoded(raw, len, "Subject", subj, sizeof subj);
    mime_header(raw, len, "Date", date, sizeof date);
    mime_parse(&mm, raw, len);

    fmt_size(len, sz, sizeof sz);
    printf("\n====================================================================\n");
    printf("From    : %s\n", from);
    printf("To      : %s\n", to);
    if (cc[0]) printf("Cc      : %s\n", cc);
    printf("Date    : %s\n", date);
    printf("Subject : %s\n", subj[0] ? subj : "(no subject)");
    if (local) printf("Stored  : local copy on this machine (%s/%s/%s.eml), %s\n", g_localdir, c->user, id, sz);
    else printf("Stored  : server copy on %s, folder %s (IMAP), %s\n", g_server, folder, sz);
    printf("--------------------------------------------------------------------\n");
    print_text(mm.text);
    if (mm.text[0] && mm.text[strlen(mm.text) - 1] != '\n') printf("\n");
    printf("--------------------------------------------------------------------\n");
    if (mm.natt) {
        printf("Attachments:\n");
        for (i = 0; i < mm.natt; i++) {
            fmt_size(mm.att[i].len, sz, sizeof sz);
            printf("  %d. %s  (%s, %s)\n", i + 1, mm.att[i].name, mm.att[i].type, sz);
        }
    }

    for (;;) {
        printf("\n%s%s[o] Show original (raw MIME)  %s[d] Delete  [b] Back\n",
               strcmp(folder, FOLDER_SENT) ? "[r] Reply  " : "", mm.natt ? "[s] Save attachment  " : "",
               inbox ? "[u] Mark unread  " : "");
        if (!read_line("Action: ", buf, sizeof buf) || buf[0] == 'b' || buf[0] == 'B' || !buf[0]) break;
        switch (tolower((unsigned char)buf[0])) {
        case 'r':
            if (strcmp(folder, FOLDER_SENT)) reply(c, from, subj, date, mm.text);
            break;
        case 's':
            if (!mm.natt) break;
            if (mm.natt == 1) save_attachment(c, &mm.att[0]);
            else if (read_line("Attachment number to save (a = all): ", buf, sizeof buf)) {
                if (buf[0] == 'a' || buf[0] == 'A')
                    for (i = 0; i < mm.natt; i++) save_attachment(c, &mm.att[i]);
                else if (atoi(buf) >= 1 && atoi(buf) <= mm.natt) save_attachment(c, &mm.att[atoi(buf) - 1]);
                else printf("No such attachment.\n");
            }
            break;
        case 'u':
            if (!inbox) break;
            if (mb_set_seen(c, folder, id, 0, err, sizeof err) == 0) printf("Marked as unread on the server.\n");
            else printf("Failed: %s\n", err);
            break;
        case 'o':
            printf("\n----- original message as stored (%zu bytes) -----\n", len);
            print_text(raw);
            printf("\n----- end of original -----\n");
            break;
        case 'd':
            if (!confirm(local ? "Delete this local copy? (y/n) [n]: " : "Delete this message from the server? (y/n) [n]: ", 0))
                break;
            if (mb_delete(c, folder, id, err, sizeof err) == 0) {
                printf("Message deleted.\n");
                deleted = 1;
            } else {
                printf("Delete failed: %s\n", err);
            }
            break;
        default:
            printf("Unknown action.\n");
        }
        if (deleted || g_eof) break;
    }
    mime_free(&mm);
    free(raw);
    return deleted;
}

static void folder_view(const creds_t *c, const char *folder) {
    char err[600], buf[32], dir[700];
    for (;;) {
        summary_t *list;
        int n, i, unread = 0, k;
        if (mb_list(c, folder, &list, &n, err, sizeof err) != 0) {
            printf("Cannot open %s: %s\n", folder_title(folder), err);
            return;
        }
        for (i = 0; i < n; i++)
            if (!list[i].seen) unread++;

        printf("\n=========== %s ", folder_title(folder));
        if (!strcmp(folder, FOLDER_LOCAL)) {
            local_dir(c->user, dir, sizeof dir);
            printf("(local copy in %s, downloaded with POP3)", dir);
        } else {
            printf("(server copy on %s, IMAP)", g_server);
        }
        printf(" : %d message(s)", n);
        if (unread) printf(", %d unread", unread);
        printf(" ===========\n");

        if (!n) {
            printf("No messages.\n");
            free(list);
            return;
        }
        printf("  #  N @  %-26s  %-34s  %s\n", strcmp(folder, FOLDER_SENT) ? "From" : "To", "Subject", "Date");
        for (i = 0; i < n; i++) {
            char d[32];
            short_date(list[i].date, d, sizeof d);
            printf("%3d  %c %c  ", i + 1, list[i].seen ? ' ' : 'N', list[i].attach ? '@' : ' ');
            print_cell(strcmp(folder, FOLDER_SENT) ? list[i].from : list[i].to, 26);
            printf("  ");
            print_cell(list[i].subject[0] ? list[i].subject : "(no subject)", 34);
            printf("  %s\n", d);
        }
        printf("(N = unread, @ = has attachments)\n");

        if (!read_line("Open message # (Enter = back): ", buf, sizeof buf) || !buf[0]) {
            free(list);
            return;
        }
        k = atoi(buf);
        if (k < 1 || k > n) printf("No message #%s.\n", buf);
        else view_message(c, folder, list[k - 1].id);
        free(list);
        if (g_eof) return;
    }
}

/* ===================== POP3 download ===================== */

static void pop3_menu(const creds_t *c) {
    char dir[700], err[600];
    int keep, dl, del, total;
    local_dir(c->user, dir, sizeof dir);
    printf("\n----- Download Inbox with POP3 (%s:%d) -----\n", g_server, g_pop3_port);
    printf("New messages are copied to %s on this machine.\n", dir);
    keep = confirm("Leave a copy on the server? (y/n) [y]: ", 1);
    if (pop3_download(c->user, c->pass, dir, keep, &dl, &del, &total, err, sizeof err) != 0) {
        printf("POP3 download failed: %s\n", err);
        return;
    }
    printf("\n%d message(s) on the server, %d new local cop%s downloaded", total, dl, dl == 1 ? "y" : "ies");
    if (!keep) printf(", %d removed from the server", del);
    printf(".\nOpen 'Local copies' to read them.\n");
}

/* ===================== menus ===================== */

static void user_menu(const creds_t *c) {
    int choice;
    do {
        printf("\n================ INLOOK MAIL : %s@%s ================\n", c->user, g_domain);
        printf("1. Compose and send email            (SMTP)\n");
        printf("2. Inbox                             (server copy, IMAP)\n");
        printf("3. Sent                              (server copy, IMAP)\n");
        printf("4. Local copies                      (on this machine)\n");
        printf("5. Download Inbox to this machine    (POP3)\n");
        printf("6. Protocol trace: %s\n", g_log_enabled ? "ON  (showing C:/S: lines)" : "OFF");
        printf("0. Logout\n");
        choice = read_choice();
        switch (choice) {
        case 1: compose(c, NULL, NULL, NULL); break;
        case 2: folder_view(c, FOLDER_INBOX); break;
        case 3: folder_view(c, FOLDER_SENT); break;
        case 4: folder_view(c, FOLDER_LOCAL); break;
        case 5: pop3_menu(c); break;
        case 6: g_log_enabled = !g_log_enabled; break;
        case 0: printf("Logged out.\n"); break;
        default: printf("Invalid choice.\n");
        }
    } while (choice != 0 && !g_eof);
}

static void register_user(void) {
    char u[64], p[128], p2[128], err[600];
    int rc;
    printf("\n----- Create account -----\n");
    if (!read_line("Choose username (a-z, 0-9, . _ -): ", u, sizeof u)) return;
    str_lower(u);
    if (!valid_username(u)) {
        printf("Invalid username. Use 1-31 characters: a-z, 0-9, '.', '_' or '-', starting with a letter or digit.\n");
        return;
    }
    read_password("Choose password: ", p, sizeof p);
    read_password("Confirm password: ", p2, sizeof p2);
    if (!p[0] || strcmp(p, p2) != 0) {
        printf("Password is empty or does not match.\n");
        return;
    }
    if (strpbrk(p, "\"\\")) {
        printf("Password must not contain quotes or backslashes.\n");
        return;
    }
    rc = mb_register(u, p, err, sizeof err);
    if (rc == 1) printf("Account created: %s@%s\n", u, g_domain);
    else printf("Registration failed: %s\n", err);
}

static void login_user(void) {
    creds_t c;
    char err[600];
    int rc;
    printf("\n----- Login -----\n");
    if (!read_line("Username: ", c.user, sizeof c.user)) return;
    str_lower(c.user);
    read_password("Password: ", c.pass, sizeof c.pass);
    if (!valid_username(c.user) || !c.pass[0]) {
        printf("Authentication failed.\n");
        return;
    }
    rc = mb_login(c.user, c.pass, err, sizeof err);
    if (rc != 1) {
        printf("Authentication failed: %s\n", err);
        return;
    }
    printf("Authentication successful. Welcome %s@%s\n", c.user, g_domain);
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
            "  --local DIR         POP3 local copies        (default ./localmail)\n"
            "  --downloads DIR     saved attachments        (default ./downloads)\n"
            "  --quiet             start with the protocol trace off\n",
            p);
}

int main(int argc, char **argv) {
    int i, choice;
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(argv[0]);
            return 0;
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
        else {
            usage(argv[0]);
            return 1;
        }
        i++;
    }
    str_lower(g_domain);
    signal(SIGPIPE, SIG_IGN);

    printf("====================================================\n");
    printf("   INLOOK EMAIL CLIENT\n");
    printf("   Mail server : %s  (SMTP %d, IMAP %d, POP3 %d)\n", g_server, g_smtp_port, g_imap_port, g_pop3_port);
    printf("   Domain      : @%s\n", g_domain);
    printf("====================================================\n");

    do {
        printf("\n1. Register a new account\n");
        printf("2. Login\n");
        printf("3. Protocol trace: %s\n", g_log_enabled ? "ON" : "OFF");
        printf("0. Exit\n");
        choice = read_choice();
        switch (choice) {
        case 1: register_user(); break;
        case 2: login_user(); break;
        case 3: g_log_enabled = !g_log_enabled; break;
        case 0: break;
        default: printf("Invalid choice.\n");
        }
    } while (choice != 0 && !g_eof);
    printf("Exiting Inlook mail client.\n");
    return 0;
}
