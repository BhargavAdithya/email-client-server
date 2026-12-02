#include "validate.h"

#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>

int valid_username(const char *s) {
    size_t i, n = strlen(s);
    if (n == 0 || n > USERNAME_MAX) return 0;
    if (!islower((unsigned char)s[0]) && !isdigit((unsigned char)s[0])) return 0;
    if (s[n - 1] == '.' || strstr(s, "..")) return 0;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(islower(c) || isdigit(c) || c == '.' || c == '_' || c == '-')) return 0;
    }
    return 1;
}

/* local part: letters, digits and . _ % + -  (no leading/trailing dot, no "..")
 * domain    : labels of letters, digits and '-', separated by dots, at least two labels */
int valid_email(const char *a) {
    const char *at = strchr(a, '@'), *p, *label;
    size_t n = strlen(a), local;
    if (!at || n > EMAIL_MAX || strchr(at + 1, '@')) return 0;
    local = (size_t)(at - a);
    if (local == 0 || local > 64 || a[0] == '.' || at[-1] == '.') return 0;
    for (p = a; p < at; p++) {
        if (!(isalnum((unsigned char)*p) || strchr("._%+-", *p))) return 0;
        if (*p == '.' && p[1] == '.') return 0;
    }
    label = at + 1;
    if (!*label || !strchr(label, '.')) return 0;
    for (p = label;; p++) {
        if (*p == '.' || *p == '\0') {
            size_t ll = (size_t)(p - label);
            if (ll == 0 || ll > 63 || label[0] == '-' || p[-1] == '-') return 0;
            if (*p == '\0') break;
            label = p + 1;
        } else if (!(isalnum((unsigned char)*p) || *p == '-')) {
            return 0;
        }
    }
    return 1;
}

int split_email(const char *addr, char *user, size_t un, char *domain, size_t dn) {
    const char *at;
    size_t i;
    if (!valid_email(addr)) return 0;
    at = strchr(addr, '@');
    if ((size_t)(at - addr) >= un || strlen(at + 1) >= dn) return 0;
    for (i = 0; addr + i < at; i++) user[i] = (char)tolower((unsigned char)addr[i]);
    user[i] = '\0';
    for (i = 0; at[1 + i]; i++) domain[i] = (char)tolower((unsigned char)at[1 + i]);
    domain[i] = '\0';
    return 1;
}

int valid_password(const char *p, const char **why) {
    size_t n = strlen(p), i;
    int letter = 0, digit = 0;
    const char *dummy;
    if (!why) why = &dummy;
    if (n < PASSWORD_MIN || n > PASSWORD_MAX) {
        *why = "The password must be 6 to 64 characters long.";
        return 0;
    }
    if (p[0] == ' ' || p[n - 1] == ' ') {
        *why = "The password must not start or end with a space.";
        return 0;
    }
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c < 0x20 || c > 0x7e) {
            *why = "The password may only use letters, digits, spaces and the usual symbols on the keyboard.";
            return 0;
        }
        if (isalpha(c)) letter = 1;
        if (isdigit(c)) digit = 1;
    }
    if (!letter || !digit) {
        *why = "The password must contain at least one letter and one digit.";
        return 0;
    }
    return 1;
}

/* Letters (any language, so UTF-8 bytes are allowed), digits, spaces and . ' -
 * Characters that have a meaning in mail headers or in the accounts file
 * (< > " \ : , ;) are refused. */
int valid_display_name(const char *s, const char **why) {
    size_t n = strlen(s), i;
    int letter = 0;
    const char *dummy;
    if (!why) why = &dummy;
    if (n == 0) {
        *why = "Please enter your name.";
        return 0;
    }
    if (n > NAME_MAX_LEN) {
        *why = "The name must be at most 60 characters long.";
        return 0;
    }
    if (s[0] == ' ' || s[n - 1] == ' ') {
        *why = "The name must not start or end with a space.";
        return 0;
    }
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80 || isalpha(c)) letter = 1;
        else if (!(isdigit(c) || c == ' ' || c == '.' || c == '\'' || c == '-')) {
            *why = "The name may only contain letters, digits, spaces and . ' -";
            return 0;
        }
    }
    if (!letter) {
        *why = "The name must contain at least one letter.";
        return 0;
    }
    return 1;
}

int parse_int(const char *s, long min, long max, long *out) {
    char *end;
    long v;
    size_t i;
    if (!s || !*s || strlen(s) > 18) return 0;
    for (i = (s[0] == '-'); s[i]; i++)
        if (!isdigit((unsigned char)s[i])) return 0; /* rejects "2.5", "3a", " 3", "+3" */
    if (s[0] == '-' && !s[1]) return 0;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || *end || v < min || v > max) return 0;
    *out = v;
    return 1;
}
