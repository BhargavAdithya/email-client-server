/*
 * Terminal input and output for the client.
 *
 * Every question the program asks goes through one of the read_* functions
 * below. They all follow the same rules:
 *   - a wrong answer is never accepted silently: the user sees why it is wrong
 *     and is asked again (no crash, no guessing);
 *   - numbers must be whole numbers in the allowed range ("2.5", "3a", "abc" are refused);
 *   - lines that are too long or contain control characters (e.g. arrow keys)
 *     are refused instead of being cut off or garbled;
 *   - Ctrl-C and end of input (Ctrl-D) are handled: while writing a message
 *     they close the compose screen and keep the draft; anywhere else they
 *     sign out and end the program cleanly.
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#include <termios.h>
#include <sys/select.h>

int g_quit = 0;
static volatile sig_atomic_t g_intr = 0;  /* Ctrl-C was pressed */
static void (*g_autosave)(void) = NULL;   /* set while composing */
static int g_autosave_every = 30;

static void on_sigint(int sig) {
    (void)sig;
    g_intr = 1;
}

void ui_init(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint; /* no SA_RESTART: Ctrl-C interrupts the wait for input */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);       /* a vanished server gives an error, not a crash */
    setvbuf(stdin, NULL, _IONBF, 0); /* so select() below sees typed lines at once */
}

void ui_compose_mode(void (*autosave)(void), int secs) {
    g_autosave = autosave;
    if (secs > 0) g_autosave_every = secs;
    g_intr = 0;
}

/* Ctrl-C or end of input. In compose mode the compose screen handles it;
 * anywhere else the whole program winds down (g_quit). */
static int closed(int eof) {
    if (g_autosave) {
        g_intr = 0;
        if (eof) g_quit = 1;
        return 0;
    }
    if (!g_quit) printf("\n%s Signing out and closing the program.\n", eof ? "End of input." : "Ctrl-C pressed.");
    g_quit = 1;
    g_intr = 0;
    return 0;
}

/* Wait until a line can be read. While composing, call the auto-save
 * function every few seconds. Returns -1 on Ctrl-C. */
static int wait_input(const char *prompt) {
    for (;;) {
        fd_set r;
        struct timeval tv;
        int rc;
        if (g_intr) return -1;
        FD_ZERO(&r);
        FD_SET(STDIN_FILENO, &r);
        tv.tv_sec = g_autosave_every;
        tv.tv_usec = 0;
        rc = select(STDIN_FILENO + 1, &r, NULL, NULL, g_autosave ? &tv : NULL);
        if (rc > 0) return 0;
        if (rc < 0) {
            if (errno == EINTR) continue; /* g_intr is checked at the top */
            return 0;
        }
        if (g_autosave) {
            g_autosave();
            printf("%s", prompt);
            fflush(stdout);
        }
    }
}

/* Read one raw line (newline removed). 1 = ok, 0 = closed, 2 = too long. */
static int get_raw(const char *prompt, char *buf, size_t n) {
    size_t l;
    if (g_quit) return 0;
    printf("%s", prompt);
    fflush(stdout);
    buf[0] = '\0';
    if (wait_input(prompt) < 0) return closed(0);
    if (!fgets(buf, (int)n, stdin)) {
        buf[0] = '\0';
        if (g_intr) return closed(0);
        return closed(1);
    }
    l = strlen(buf);
    if (l > 0 && buf[l - 1] == '\n') buf[--l] = '\0';
    else if (!feof(stdin)) { /* the line did not fit: drop the rest of it */
        int ch;
        while ((ch = getchar()) != '\n' && ch != EOF) { }
        return 2;
    }
    if (l > 0 && buf[l - 1] == '\r') buf[--l] = '\0';
    return 1;
}

int read_line(const char *prompt, char *buf, size_t n) {
    for (;;) {
        unsigned char *p;
        int bad = 0, r = get_raw(prompt, buf, n);
        if (r == 0) return 0;
        if (r == 2) {
            printf("  That is too long (at most %zu characters). Please try again.\n", n - 2);
            continue;
        }
        for (p = (unsigned char *)buf; *p; p++) {
            if (*p == '\t') *p = ' ';
            else if (*p < 0x20 || *p == 0x7f) bad = 1;
        }
        if (bad) {
            printf("  That contains control characters (for example from the arrow keys). Please type it again.\n");
            continue;
        }
        return 1;
    }
}

static void trim(char *s) {
    size_t n = strlen(s), i = 0;
    while (n && s[n - 1] == ' ') s[--n] = '\0';
    while (s[i] == ' ') i++;
    if (i) memmove(s, s + i, n - i + 1);
}

int read_menu(const char *prompt, int min, int max, int allow_empty) {
    char b[64];
    long v;
    for (;;) {
        if (!read_line(prompt, b, sizeof b)) return UI_CLOSED;
        trim(b);
        if (!b[0]) {
            if (allow_empty) return UI_EMPTY;
            printf("  Please type a number from %d to %d.\n", min, max);
            continue;
        }
        if (parse_int(b, min, max, &v)) return (int)v;
        if (strchr(b, '.') || strchr(b, ','))
            printf("  '%s' is not a whole number. Please type a number from %d to %d.\n", b, min, max);
        else if (parse_int(b, -999999999L, 999999999L, &v))
            printf("  %s is not one of the choices. Please type a number from %d to %d.\n", b, min, max);
        else
            printf("  '%s' is not a number. Please type a number from %d to %d.\n", b, min, max);
    }
}

int read_yes_no(const char *prompt, int def) {
    char b[16];
    for (;;) {
        if (!read_line(prompt, b, sizeof b)) return UI_CLOSED;
        trim(b);
        if (!b[0] && def >= 0) return def;
        if (!strcasecmp(b, "y") || !strcasecmp(b, "yes")) return 1;
        if (!strcasecmp(b, "n") || !strcasecmp(b, "no")) return 0;
        printf("  Please answer y (yes) or n (no).\n");
    }
}

/* An action letter with an optional number: "r", "r 2", "r2", or just "2"
 * when need_letter is 0. Returns 1 (act/num set; num 0 = none), UI_EMPTY or UI_CLOSED. */
int read_action(const char *prompt, const char *letters, int maxnum, int need_letter, char *act, int *num) {
    char b[64], *p;
    long v;
    for (;;) {
        if (!read_line(prompt, b, sizeof b)) return UI_CLOSED;
        trim(b);
        if (!b[0]) return UI_EMPTY;
        *act = 0;
        *num = 0;
        p = b;
        if (isalpha((unsigned char)*p)) {
            *act = (char)tolower((unsigned char)*p);
            p++;
            if (!*act || !strchr(letters, *act) || (*p && *p != ' ' && !isdigit((unsigned char)*p))) {
                printf("  '%s' is not one of the choices. Type one of the letters shown in [brackets]%s.\n", b,
                       maxnum > 1 ? ", optionally followed by a number" : "");
                continue;
            }
            while (*p == ' ') p++;
        } else if (need_letter) {
            printf("  Please type one of the letters shown in [brackets].\n");
            continue;
        }
        if (*p) {
            if (maxnum < 1 || !parse_int(p, 1, maxnum, &v)) {
                if (maxnum < 1) printf("  '%s' is not one of the choices.\n", b);
                else printf("  '%s' is not valid. The number must be a whole number from 1 to %d.\n", p, maxnum);
                continue;
            }
            *num = (int)v;
        } else if (!*act) {
            continue;
        }
        return 1;
    }
}

int read_password(const char *prompt, char *buf, size_t n) {
    struct termios old, nw;
    int ok, tty = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &old) == 0;
    if (tty) { /* turn off echo so the password is not shown */
        nw = old;
        nw.c_lflag &= (tcflag_t)~ECHO;
        tcsetattr(STDIN_FILENO, TCSANOW, &nw);
    }
    ok = read_line(prompt, buf, n);
    if (tty) {
        tcsetattr(STDIN_FILENO, TCSANOW, &old);
        printf("\n");
    }
    return ok;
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
 * Control characters other than tab are dropped. 0 ok, -1 closed. */
int read_body(sbuf *body, size_t *pos) {
    char buf[4096];
    int line_start = 1, warned = 0;
    for (;;) {
        size_t l, i, o;
        if (wait_input("") < 0) {
            closed(0);
            return -1;
        }
        if (!fgets(buf, sizeof buf, stdin)) {
            closed(!g_intr);
            return -1;
        }
        if (line_start && (!strcmp(buf, ".\n") || !strcmp(buf, ".\r\n") || !strcmp(buf, "."))) return 0;
        for (i = o = 0; buf[i]; i++) {
            unsigned char ch = (unsigned char)buf[i];
            if (ch == '\r' && buf[i + 1] == '\n') continue;
            if (ch >= 0x20 || ch == '\t' || ch == '\n') buf[o++] = (char)ch;
        }
        buf[o] = '\0';
        l = o;
        line_start = l > 0 && buf[l - 1] == '\n';
        if (body->len + l > MAX_BODY) {
            if (!warned) printf("  (The text is limited to 1 MB; further lines are ignored. Type '.' to finish.)\n");
            warned = 1;
            continue;
        }
        sb_insert(body, *pos, buf);
        *pos += l;
    }
}

/* ===================== output helpers ===================== */

void print_text(const char *s) {
    for (; *s; s++)
        if (*s != '\r') putchar(*s);
}

/* Print s in a column of `width` characters (UTF-8 aware). */
void print_cell(const char *s, int width) {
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

void fmt_time(time_t t, const char *raw, const char *fmt, char *out, size_t n) {
    if (t > 0) strftime(out, n, fmt, localtime(&t));
    else snprintf(out, n, "%.24s", raw);
}

void fmt_size(size_t n, char *out, size_t on) {
    if (n < 1024) snprintf(out, on, "%zu B", n);
    else if (n < 1024 * 1024) snprintf(out, on, "%.1f KB", n / 1024.0);
    else snprintf(out, on, "%.1f MB", n / 1048576.0);
}

/* "Bob <bob@x>" -> "bob@x" (lowercase) */
void addr_of(const char *s, char *out, size_t n) {
    const char *lt = strchr(s, '<'), *gt;
    if (lt && (gt = strchr(lt, '>')) != NULL) snprintf(out, n, "%.*s", (int)(gt - lt - 1), lt + 1);
    else snprintf(out, n, "%.250s", s);
    while (*out == ' ') memmove(out, out + 1, strlen(out));
    out[strcspn(out, " ")] = '\0';
    str_lower(out);
}

/* "\"Bob Jones\" <bob@x>" -> "Bob Jones"; a bare address stays as it is. */
void name_of(const char *s, char *out, size_t n) {
    const char *lt = strchr(s, '<');
    size_t l;
    while (*s == ' ' || *s == '"') s++;
    if (!lt || lt <= s) {
        snprintf(out, n, "%s", s);
        return;
    }
    l = (size_t)(lt - s);
    while (l && (s[l - 1] == ' ' || s[l - 1] == '"')) l--;
    if (!l) addr_of(lt, out, n);
    else snprintf(out, n, "%.*s", (int)(l < n ? l : n - 1), s);
}

int is_me(const creds_t *c, const char *addr) {
    char a[256];
    addr_of(addr, a, sizeof a);
    return !strcmp(a, c->addr);
}

const char *guess_type(const char *name) {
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
int blocked_type(const char *name) {
    static const char *ext[] = {"exe", "com", "bat", "cmd", "scr", "pif", "msi", "msp", "cpl", "vbs", "vbe",
                                "js",  "jse", "wsf", "wsh", "ps1", "hta", "jar", "reg", "lnk", "inf", "dll"};
    const char *dot = strrchr(name, '.');
    size_t i;
    if (dot)
        for (i = 0; i < sizeof ext / sizeof ext[0]; i++)
            if (!strcasecmp(dot + 1, ext[i])) return 1;
    return 0;
}

const char *folder_title(const char *folder) {
    if (!strcmp(folder, FOLDER_INBOX)) return "Inbox";
    if (!strcmp(folder, FOLDER_SENT)) return "Sent";
    if (!strcmp(folder, FOLDER_DRAFTS)) return "Drafts";
    if (!strcmp(folder, FOLDER_TRASH)) return "Trash";
    return "Saved on this computer";
}

static void between(const char *s, char open, char close, char *out, size_t n) {
    const char *a = strchr(s, open), *b = a ? strchr(a + 1, close) : NULL;
    if (a && b) snprintf(out, n, "%.*s", (int)(b - a - 1), a + 1);
    else out[0] = '\0';
}

/* Turn a server reply such as "550 5.1.1 <x@inlook.test>: ... User unknown"
 * into a sentence. The original text is still visible with --trace. */
const char *friendly(const char *e, char *out, size_t n) {
    char a[256];
    between(e, '<', '>', a, sizeof a);
    if (strstr(e, "shutting down"))
        snprintf(out, n, "The mail server is shutting down. Please try again when it is back.");
    else if (strstr(e, "Cannot connect")) {
        const char *o = strchr(e, '('), *c = strrchr(e, ')');
        snprintf(out, n, "The mail server is not available (%.*s). Press Enter at the menu to try again.",
                 o && c > o ? (int)(c - o - 1) : 0, o ? o + 1 : "");
    }
    else if (strstr(e, "was lost"))
        snprintf(out, n, "%s Please try again.", e);
    else if (strstr(e, "User unknown"))
        snprintf(out, n, "There is no mailbox called %s.", a[0] ? a : "that");
    else if (strstr(e, "Relaying denied"))
        snprintf(out, n, "%s is outside @%s. This server only delivers mail inside its own domain.", a[0] ? a : "That address",
                 g_domain);
    else if (strstr(e, "size exceeds") || strstr(e, "TOOBIG"))
        snprintf(out, n, "The message is too large for the mail server.");
    else if (strstr(e, "Too many connections"))
        snprintf(out, n, "The mail server is busy (too many connections). Please try again in a moment.");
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
