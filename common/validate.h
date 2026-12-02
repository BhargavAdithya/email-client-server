/*
 * Input validation shared by the server and the client, so both sides apply
 * exactly the same rules. Each check returns 1 when the value is valid.
 * Functions with a `why` argument set it to a sentence for the user.
 */
#ifndef VALIDATE_H
#define VALIDATE_H

#include <stddef.h>

#define USERNAME_MAX 31   /* the part before @ in an account address */
#define PASSWORD_MIN 6
#define PASSWORD_MAX 64
#define NAME_MAX_LEN 60   /* display name, e.g. "Alice Smith" */
#define EMAIL_MAX 254     /* RFC 5321 limit for a whole address */

/* Account name (part before @): 1-31 of a-z 0-9 . _ -, starting with a letter
 * or digit, no "..", not ending with '.'. Must already be lowercase. */
int valid_username(const char *s);

/* General address syntax "local@domain.tld" (any domain). Case-insensitive. */
int valid_email(const char *a);

/* "Alice@Inlook.test" -> user "alice", domain "inlook.test" (lowercased).
 * Returns 1 if the address is valid. */
int split_email(const char *addr, char *user, size_t un, char *domain, size_t dn);

int valid_password(const char *p, const char **why);
int valid_display_name(const char *n, const char **why);

/* Strict whole-number parsing: "3" ok; "3.0", "2.5", "3a", " ", "+3" are not.
 * Returns 1 and sets *out when s is an integer between min and max. */
int parse_int(const char *s, long min, long max, long *out);

#endif
