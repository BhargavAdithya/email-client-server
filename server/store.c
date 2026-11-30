/*
 * Mail storage on disk (the "server copy"):
 *
 *   <data>/users.txt                       username:password per line
 *   <data>/mail/<user>/<Folder>/<uid>.eml  one RFC 5322 message per file
 *   <data>/mail/<user>/<Folder>/<uid>.flags  "\Seen \Deleted" (optional)
 *   <data>/mail/<user>/<Folder>/.uidnext, .uidvalidity
 *
 * Folders are INBOX, Sent, Drafts and Trash. They are created on first use,
 * so accounts made by an older version get the new folders automatically.
 */
#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/file.h>

void user_dir(const char *u, char *out, size_t n) { snprintf(out, n, "%s/mail/%s", g_datadir, u); }

static void folder_dir(const char *u, const char *f, char *out, size_t n) {
    snprintf(out, n, "%s/mail/%s/%s", g_datadir, u, f);
}

static void msg_path(const char *u, const char *f, unsigned uid, const char *ext, char *out, size_t n) {
    snprintf(out, n, "%s/mail/%s/%s/%u.%s", g_datadir, u, f, uid, ext);
}

int store_init(void) {
    char p[700];
    snprintf(p, sizeof p, "%s/mail", g_datadir);
    return mkdir_p(p);
}

const char *folder_canon(const char *name) {
    if (!strcasecmp(name, "INBOX")) return "INBOX";
    if (!strcasecmp(name, "Sent")) return "Sent";
    if (!strcasecmp(name, "Drafts")) return "Drafts";
    if (!strcasecmp(name, "Trash")) return "Trash";
    return NULL;
}

/* ---------- users ---------- */

static int users_lookup(const char *u, const char *pass) {
    char path[700], line[512];
    FILE *f;
    int ok = 0;
    snprintf(path, sizeof path, "%s/users.txt", g_datadir);
    f = fopen(path, "r");
    if (!f) return 0;
    while (fgets(line, sizeof line, f)) {
        char *c;
        line[strcspn(line, "\r\n")] = '\0';
        c = strchr(line, ':');
        if (!c) continue;
        *c = '\0';
        if (!strcmp(line, u)) {
            ok = pass ? !strcmp(c + 1, pass) : 1;
            break;
        }
    }
    fclose(f);
    return ok;
}

int user_exists(const char *u) { return valid_username(u) && users_lookup(u, NULL); }
int user_check(const char *u, const char *p) { return valid_username(u) && users_lookup(u, p); }

static int ensure_folder(const char *u, const char *f) {
    char d[800], p[900];
    folder_dir(u, f, d, sizeof d);
    if (mkdir_p(d) != 0) return -1;
    snprintf(p, sizeof p, "%s/.uidvalidity", d);
    if (access(p, F_OK) != 0) {
        char v[32];
        int n = snprintf(v, sizeof v, "%ld\n", (long)time(NULL));
        write_file_atomic(p, v, (size_t)n);
    }
    return 0;
}

int user_add(const char *u, const char *p) {
    char path[700];
    int fd, rc = 0;
    if (!valid_username(u) || !p[0] || strlen(p) > 100 || strpbrk(p, "\r\n")) return 2;
    snprintf(path, sizeof path, "%s/users.txt", g_datadir);
    fd = open(path, O_RDWR | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return -1;
    flock(fd, LOCK_EX);
    if (users_lookup(u, NULL)) rc = 1;
    else if (dprintf(fd, "%s:%s\n", u, p) < 0) rc = -1;
    flock(fd, LOCK_UN);
    close(fd);
    if (rc == 0) {
        ensure_folder(u, "INBOX");
        ensure_folder(u, "Sent");
        ensure_folder(u, "Drafts");
        ensure_folder(u, "Trash");
    }
    return rc;
}

/* ---------- messages ---------- */

static int cmp_uint(const void *a, const void *b) {
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}

int store_list(const char *u, const char *f, unsigned **uids) {
    char d[800];
    DIR *dp;
    struct dirent *e;
    unsigned *arr = NULL;
    int n = 0, cap = 0;
    *uids = NULL;
    folder_dir(u, f, d, sizeof d);
    dp = opendir(d);
    if (!dp) return 0;
    while ((e = readdir(dp)) != NULL) {
        char *end;
        unsigned long v = strtoul(e->d_name, &end, 10);
        if (end == e->d_name || strcmp(end, ".eml") != 0 || v == 0) continue;
        if (n == cap) {
            unsigned *na;
            cap = cap ? cap * 2 : 32;
            na = realloc(arr, (size_t)cap * sizeof *arr);
            if (!na) break;
            arr = na;
        }
        arr[n++] = (unsigned)v;
    }
    closedir(dp);
    if (n) qsort(arr, (size_t)n, sizeof *arr, cmp_uint);
    *uids = arr;
    return n;
}

static unsigned read_uint_file(const char *path, unsigned def) {
    size_t len;
    char *s = read_file(path, &len);
    unsigned v = def;
    if (s) {
        unsigned long x = strtoul(s, NULL, 10);
        if (x) v = (unsigned)x;
        free(s);
    }
    return v;
}

unsigned store_uidvalidity(const char *u, const char *f) {
    char p[900];
    ensure_folder(u, f);
    snprintf(p, sizeof p, "%s/mail/%s/%s/.uidvalidity", g_datadir, u, f);
    return read_uint_file(p, 1);
}

unsigned store_uidnext(const char *u, const char *f) {
    char p[900];
    snprintf(p, sizeof p, "%s/mail/%s/%s/.uidnext", g_datadir, u, f);
    return read_uint_file(p, 1);
}

int store_add(const char *u, const char *f, const char *data, size_t len, int flags, unsigned *uid_out) {
    char d[800], p[900], nb[32];
    int fd, n, rc;
    ssize_t r;
    unsigned uid;
    if (ensure_folder(u, f) != 0) return -1;
    folder_dir(u, f, d, sizeof d);

    /* allocate the next UID under an exclusive lock */
    snprintf(p, sizeof p, "%s/.uidnext", d);
    fd = open(p, O_RDWR | O_CREAT, 0600);
    if (fd < 0) return -1;
    flock(fd, LOCK_EX);
    memset(nb, 0, sizeof nb);
    r = read(fd, nb, sizeof nb - 1);
    uid = r > 0 ? (unsigned)strtoul(nb, NULL, 10) : 0;
    if (uid == 0) uid = 1;
    n = snprintf(nb, sizeof nb, "%u\n", uid + 1);
    if (lseek(fd, 0, SEEK_SET) < 0 || ftruncate(fd, 0) != 0 || write(fd, nb, (size_t)n) != n) {
        flock(fd, LOCK_UN);
        close(fd);
        return -1;
    }

    if (flags) store_set_flags(u, f, uid, flags);
    msg_path(u, f, uid, "eml", p, sizeof p);
    rc = write_file_atomic(p, data, len);
    flock(fd, LOCK_UN);
    close(fd);
    if (rc == 0 && uid_out) *uid_out = uid;
    return rc;
}

char *store_read(const char *u, const char *f, unsigned uid, size_t *len) {
    char p[900];
    msg_path(u, f, uid, "eml", p, sizeof p);
    return read_file(p, len);
}

long store_size(const char *u, const char *f, unsigned uid) {
    char p[900];
    struct stat st;
    msg_path(u, f, uid, "eml", p, sizeof p);
    return stat(p, &st) == 0 ? (long)st.st_size : 0;
}

/* System flags (RFC 3501) plus two keywords that remember which folder a
 * message came from before it was moved to Trash, so Restore can put it back. */
static const struct { int bit; const char *name; } FLAG_NAMES[] = {
    {F_SEEN, "\\Seen"},   {F_ANSWERED, "\\Answered"}, {F_DELETED, "\\Deleted"},
    {F_DRAFT, "\\Draft"}, {F_FROM_SENT, "$FromSent"}, {F_FROM_DRAFTS, "$FromDrafts"},
};
#define NFLAGS (int)(sizeof FLAG_NAMES / sizeof FLAG_NAMES[0])

/* "(\Seen $FromSent)" -> bits. Unknown flags are ignored. */
int flags_parse(const char *s) {
    int fl = 0, i;
    while (*s) {
        size_t n;
        while (*s == ' ' || *s == '(' || *s == ')' || *s == '\n' || *s == '\r') s++;
        n = strcspn(s, " ()\r\n");
        for (i = 0; i < NFLAGS && n; i++)
            if (strlen(FLAG_NAMES[i].name) == n && !strncasecmp(s, FLAG_NAMES[i].name, n)) fl |= FLAG_NAMES[i].bit;
        s += n;
    }
    return fl;
}

void flags_str(int flags, char *out, size_t n) {
    size_t o = 0;
    int i;
    out[0] = '\0';
    for (i = 0; i < NFLAGS; i++)
        if ((flags & FLAG_NAMES[i].bit) && o + strlen(FLAG_NAMES[i].name) + 2 < n)
            o += (size_t)snprintf(out + o, n - o, "%s%s", o ? " " : "", FLAG_NAMES[i].name);
}

int store_get_flags(const char *u, const char *f, unsigned uid) {
    char p[900];
    size_t len;
    char *s;
    int fl;
    msg_path(u, f, uid, "flags", p, sizeof p);
    s = read_file(p, &len);
    if (!s) return 0;
    fl = flags_parse(s);
    free(s);
    return fl;
}

void store_set_flags(const char *u, const char *f, unsigned uid, int flags) {
    char p[900], s[160];
    msg_path(u, f, uid, "flags", p, sizeof p);
    if (!flags) {
        unlink(p);
        return;
    }
    flags_str(flags, s, sizeof s);
    strcat(s, "\n");
    write_file_atomic(p, s, strlen(s));
}

int store_delete(const char *u, const char *f, unsigned uid) {
    char p[900];
    msg_path(u, f, uid, "flags", p, sizeof p);
    unlink(p);
    msg_path(u, f, uid, "eml", p, sizeof p);
    return unlink(p);
}

/* Copy a message and its flags to another folder (IMAP COPY / MOVE). */
int store_copy(const char *u, const char *from, unsigned uid, const char *to, unsigned *newuid) {
    size_t len;
    char *data = store_read(u, from, uid, &len);
    int rc;
    if (!data) return -1;
    rc = store_add(u, to, data, len, store_get_flags(u, from, uid) & ~F_DELETED, newuid);
    free(data);
    return rc;
}
