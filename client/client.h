#ifndef CLIENT_H
#define CLIENT_H

#include "util.h"
#include "net.h"

extern char g_server[256];
extern int g_smtp_port, g_pop3_port, g_imap_port;
extern char g_domain[128];
extern char g_localdir[512];      /* POP3 local copies          */
extern char g_dldir[512];         /* saved attachments          */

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

/* ---------- mailbox.c: mailbox operations built on the protocols ---------- */
typedef struct { char user[64]; char pass[128]; } creds_t;
typedef struct {
    char id[64];          /* IMAP UID, or local file id */
    char from[256], to[512], subject[256], date[64];
    int seen, attach;
    long size;
} summary_t;

#define FOLDER_INBOX "INBOX"
#define FOLDER_SENT  "Sent"
#define FOLDER_LOCAL "Local"

void local_dir(const char *user, char *out, size_t n);
int mb_login(const char *u, const char *p, char *err, size_t en);      /* 1 ok, 0 rejected, -1 error */
int mb_register(const char *u, const char *p, char *err, size_t en);   /* 1 ok, 0 rejected, -1 error */
int mb_list(const creds_t *c, const char *folder, summary_t **out, int *n, char *err, size_t en);
char *mb_load(const creds_t *c, const char *folder, const char *id, int peek, size_t *len, char *err, size_t en);
int mb_set_seen(const creds_t *c, const char *folder, const char *id, int seen, char *err, size_t en);
int mb_delete(const creds_t *c, const char *folder, const char *id, char *err, size_t en);
int mb_send(const creds_t *c, const char *to, const char *cc, const char *bcc, const char *subject,
            const char *body, const mime_att *atts, int natt, int *nrcpt, int *saved, char *err, size_t en);

#endif
