/* Small helpers shared by the mail server and the mail client. */
#ifndef UTIL_H
#define UTIL_H

#include <stddef.h>
#include <stdarg.h>
#include "log.h"
#include "validate.h"

/* Growable byte buffer, always NUL-terminated. */
typedef struct {
    char *data;
    size_t len, cap;
} sbuf;

void sb_init(sbuf *b);
void sb_free(sbuf *b);
void sb_clear(sbuf *b);
void sb_append(sbuf *b, const void *p, size_t n);
void sb_puts(sbuf *b, const char *s);
void sb_vprintf(sbuf *b, const char *fmt, va_list ap);
void sb_printf(sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_json_str(sbuf *b, const char *s);              /* appends "escaped" */
void sb_json_strn(sbuf *b, const char *s, size_t n);

/* Base64 (RFC 4648). wrap=1 inserts CRLF every 76 chars (MIME style). */
char *b64_encode(const unsigned char *in, size_t n, int wrap, size_t *outlen);
unsigned char *b64_decode(const char *in, size_t n, size_t *outlen);

/* SMTP/POP3 transparency: CRLF line endings and leading '.' doubled. */
void dot_stuff(sbuf *out, const char *data, size_t len);

int mkdir_p(const char *path);
char *read_file(const char *path, size_t *len);
int write_file_atomic(const char *path, const void *data, size_t len);

void random_hex(char *out, size_t nbytes);   /* out needs 2*nbytes+1 */
void rfc5322_date(char *buf, size_t n);
void str_lower(char *s);

/* Split a protocol command line in place: "MAIL FROM:<a>" -> verb "MAIL",
 * *arg = "FROM:<a>" (leading spaces skipped; "" when there is no argument).
 * Used by the SMTP and POP3 servers. */
char *split_verb(char *line, char **arg);

#endif
