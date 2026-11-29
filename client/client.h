#ifndef CLIENT_H
#define CLIENT_H

#include "util.h"
#include "net.h"

extern char g_server[256];
extern int g_smtp_port, g_pop3_port, g_imap_port;
extern char g_domain[128];
extern char g_localdir[512];
extern char g_webdir[512];

/* ---------- http.c: tiny HTTP/1.1 server for the web UI ---------- */
#define MAX_KV 200
typedef struct { char *key; char *val; } kv_t;
typedef struct { kv_t kv[MAX_KV]; int n; } form_t;
typedef struct {
    char method[16];
    char path[512];
    char query[4096];
    char sid[80];
    sbuf raw;
    char *body;
    size_t body_len;
} http_req;

int http_read(int fd, http_req *r);   /* 0 ok, -1 bad/closed, -2 too large */
void form_parse(form_t *f, char *s);   /* application/x-www-form-urlencoded */
const char *form_get(const form_t *f, const char *key);
void http_reply(int fd, int status, const char *ctype, const char *extra, const void *body, size_t len);
void http_json(int fd, int status, const char *extra, sbuf *b);
void http_error(int fd, int status, const char *msg);
void http_file(int fd, const char *name, const char *ctype);

/* ---------- api.c ---------- */
void api_handle(int fd, http_req *r);

/* ---------- proto.c: SMTP / IMAP / POP3 clients ---------- */
typedef struct { conn_t c; int tagn; } imap_c;
typedef void (*imap_cb)(void *ctx, const char *line, const char *lit, size_t litlen);
int imap_connect(imap_c *m, char *err, size_t en);
int imap_login(imap_c *m, const char *user, const char *pass, char *err, size_t en);
int imap_cmd(imap_c *m, imap_cb cb, void *ctx, char *err, size_t en, const char *fmt, ...)
    __attribute__((format(printf, 6, 7)));
int imap_append(imap_c *m, const char *folder, const char *flags, const char *data, size_t len, char *err, size_t en);
void imap_logout(imap_c *m);
void imap_quote(sbuf *b, const char *s);
int smtp_send(const char *user, const char *pass, const char *from, char rcpts[][256], int nr,
              const char *msg, size_t len, char *err, size_t en);
int pop3_download(const char *user, const char *pass, const char *dir, int keep,
                  int *downloaded, int *deleted, int *total, char *err, size_t en);

/* ---------- mime.c: build and parse RFC 5322 / MIME messages ---------- */
#define MIME_MAX_ATT 32
typedef struct { char name[256]; char type[128]; unsigned char *data; size_t len; } mime_att;
typedef struct { char *text; char *html; mime_att att[MIME_MAX_ATT]; int natt; } mime_msg;
int mime_header(const char *msg, size_t len, const char *name, char *out, size_t outn);
void mime_header_decoded(const char *msg, size_t len, const char *name, char *out, size_t outn);
void mime_parse(mime_msg *m, const char *msg, size_t len);
void mime_free(mime_msg *m);
char *mime_build(const char *from, const char *to, const char *cc, const char *subject, const char *body,
                 const mime_att *atts, int natt, size_t *outlen);

#endif
