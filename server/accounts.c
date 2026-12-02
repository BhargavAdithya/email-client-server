/*
 * User accounts: <data>/users.txt, one account per line:
 *
 *     alice:$sha256$20000$<salt>$<hash>:Alice Smith
 *     ^user ^password hash                ^display name
 *
 * Passwords are never stored. The server stores a salted, slow hash:
 *   - salt: 16 random bytes, different for every account, so two people with
 *     the same password get different hashes and precomputed tables are useless;
 *   - 20000 rounds of SHA-256, so guessing passwords from a stolen file is slow.
 * To check a password, the server hashes what the user typed with the stored
 * salt and compares the result.
 * (Production servers use bcrypt, scrypt or Argon2, which work the same way but
 * are tuned to be even harder to attack. SHA-256 keeps this project free of
 * external libraries.)
 *
 * Older versions stored "user:password" in plain text. Such an account still
 * signs in, and its line is rewritten with a hash the first time it does.
 *
 * Addresses: the account "alice" owns the address alice@<domain>. Clients may
 * sign in with the full address (alice@inlook.test) or just "alice".
 */
#include "server.h"
#include "sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>

#define HASH_ROUNDS 20000
#define HASH_TAG "$sha256$"

static void users_path(char *out, size_t n) { snprintf(out, n, "%s/users.txt", g_datadir); }

/* Every change to users.txt happens while holding this lock, so two
 * registrations at the same moment cannot corrupt the file. */
static int lock_users(void) {
    char p[700];
    int fd;
    snprintf(p, sizeof p, "%s/users.lock", g_datadir);
    fd = open(p, O_RDWR | O_CREAT, 0600);
    if (fd >= 0) flock(fd, LOCK_EX);
    return fd;
}

static void unlock_users(int fd) {
    if (fd < 0) return;
    flock(fd, LOCK_UN);
    close(fd);
}

static void to_hex(const unsigned char *b, size_t n, char *out) {
    size_t i;
    for (i = 0; i < n; i++) snprintf(out + 2 * i, 3, "%02x", b[i]);
}

static void hash_password(const char *salt, const char *pass, int rounds, char hex[65]) {
    unsigned char h[32];
    sha256_ctx c;
    int i;
    sha256_init(&c);
    sha256_update(&c, salt, strlen(salt));
    sha256_update(&c, ":", 1);
    sha256_update(&c, pass, strlen(pass));
    sha256_final(&c, h);
    for (i = 1; i < rounds; i++) { /* key stretching: make every guess cost 20000 hashes */
        sha256_init(&c);
        sha256_update(&c, h, sizeof h);
        sha256_update(&c, salt, strlen(salt));
        sha256_update(&c, pass, strlen(pass));
        sha256_final(&c, h);
    }
    to_hex(h, sizeof h, hex);
}

/* "$sha256$20000$salt$hash" for a new password */
static void make_hash_field(const char *pass, char *out, size_t n) {
    char salt[33], hex[65];
    random_hex(salt, 16);
    hash_password(salt, pass, HASH_ROUNDS, hex);
    snprintf(out, n, HASH_TAG "%d$%s$%s", HASH_ROUNDS, salt, hex);
}

/* Compare without stopping at the first difference, so the time taken does
 * not reveal how much of a guess was right. */
static int same(const char *a, const char *b) {
    size_t na = strlen(a), nb = strlen(b), i;
    unsigned char d = na != nb;
    for (i = 0; i < na && i < nb; i++) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

static int verify(const char *field, const char *pass) {
    char salt[64], hex[65];
    int rounds;
    const char *p, *q;
    if (strncmp(field, HASH_TAG, strlen(HASH_TAG)) != 0) return same(field, pass); /* old plain-text line */
    p = field + strlen(HASH_TAG);
    rounds = atoi(p);
    if (rounds < 1 || rounds > 10000000 || !(p = strchr(p, '$')) || !(q = strchr(p + 1, '$'))) return 0;
    if ((size_t)(q - p - 1) >= sizeof salt) return 0;
    snprintf(salt, sizeof salt, "%.*s", (int)(q - p - 1), p + 1);
    hash_password(salt, pass, rounds, hex);
    return same(hex, q + 1);
}

/* Find the line of `user`. Copies the password field and the name. */
static int find_user(const char *user, char *field, size_t fn, char *name, size_t nn) {
    char path[700], line[1024];
    FILE *f;
    int found = 0;
    users_path(path, sizeof path);
    if (!(f = fopen(path, "r"))) return 0;
    while (fgets(line, sizeof line, f)) {
        char *c1, *c2 = NULL;
        line[strcspn(line, "\r\n")] = '\0';
        if (!(c1 = strchr(line, ':'))) continue;
        *c1++ = '\0';
        if (strcmp(line, user) != 0) continue;
        if (!strncmp(c1, HASH_TAG, strlen(HASH_TAG)) && (c2 = strchr(c1, ':')) != NULL) *c2++ = '\0';
        if (field) snprintf(field, fn, "%s", c1);
        if (name) snprintf(name, nn, "%s", c2 ? c2 : "");
        found = 1;
        break;
    }
    fclose(f);
    return found;
}

/* Replace the old plain-text line of `user` with a hashed one. */
static void upgrade_line(const char *user, const char *pass) {
    char path[700], field[200], *data, *line, *save;
    size_t len;
    sbuf out;
    int lk = lock_users();
    users_path(path, sizeof path);
    data = read_file(path, &len);
    if (!data) {
        unlock_users(lk);
        return;
    }
    sb_init(&out);
    for (line = strtok_r(data, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        size_t ul = strlen(user);
        if (!strncmp(line, user, ul) && line[ul] == ':' && strncmp(line + ul + 1, HASH_TAG, strlen(HASH_TAG)) != 0) {
            make_hash_field(pass, field, sizeof field);
            sb_printf(&out, "%s:%s:\n", user, field);
        } else {
            sb_printf(&out, "%s\n", line);
        }
    }
    if (write_file_atomic(path, out.data, out.len) == 0) log_line("Account %s@%s: old plain-text password replaced by a hash", user, g_domain);
    sb_free(&out);
    free(data);
    unlock_users(lk);
}

int account_user(const char *login, char *user, size_t n) {
    char u[64], d[256];
    if (strchr(login, '@')) {
        if (!split_email(login, u, sizeof u, d, sizeof d) || strcmp(d, g_domain) != 0) return 0;
    } else {
        snprintf(u, sizeof u, "%s", login);
        str_lower(u);
    }
    if (!valid_username(u)) return 0;
    snprintf(user, n, "%s", u);
    return 1;
}

int account_exists(const char *user) { return valid_username(user) && find_user(user, NULL, 0, NULL, 0); }

int account_check(const char *login, const char *pass, char *user, size_t un) {
    char u[64], field[200];
    if (!account_user(login, u, sizeof u) || !find_user(u, field, sizeof field, NULL, 0) || !verify(field, pass))
        return 0;
    if (strncmp(field, HASH_TAG, strlen(HASH_TAG)) != 0) upgrade_line(u, pass);
    snprintf(user, un, "%s", u);
    return 1;
}

void account_name(const char *user, char *name, size_t n) {
    name[0] = '\0';
    find_user(user, NULL, 0, name, n);
}

int account_add(const char *user, const char *pass, const char *name) {
    char path[700], field[200];
    FILE *f;
    int lk, rc = 0;
    if (!valid_username(user) || !valid_password(pass, NULL) || !valid_display_name(name, NULL)) return 2;
    users_path(path, sizeof path);
    lk = lock_users();
    if (lk < 0) return -1;
    if (find_user(user, NULL, 0, NULL, 0)) rc = 1;
    else {
        make_hash_field(pass, field, sizeof field);
        if (!(f = fopen(path, "a"))) rc = -1;
        else {
            fchmod(fileno(f), 0600);
            if (fprintf(f, "%s:%s:%s\n", user, field, name) < 0) rc = -1;
            if (fclose(f) != 0) rc = -1;
        }
    }
    unlock_users(lk);
    if (rc == 0) store_create_mailbox(user);
    return rc;
}

/* A short pause after a wrong password makes guessing passwords over the
 * network slow (only one guess per second per connection). */
void auth_failed_delay(void) { sleep(1); }
