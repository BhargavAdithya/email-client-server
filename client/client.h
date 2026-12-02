#ifndef CLIENT_H
#define CLIENT_H

#include <time.h>
#include <stddef.h>
#include "util.h"
#include "net.h"

extern char g_server[256];
extern int g_smtp_port, g_pop3_port, g_imap_port;
extern char g_domain[128];
extern char g_localdir[512];      /* POP3 local copies          */
extern char g_dldir[512];         /* saved attachments          */

/* ---------- proto.c: SMTP / IMAP / POP3 clients ---------- */
typedef struct { conn_t c; int tagn; char ok[256]; char bye[256]; } imap_c; /* ok = text of the last tagged OK */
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

/* Everything needed to write one message. Unused fields may be NULL/"". */
typedef struct {
    const char *from, *from_name, *to, *cc, *bcc, *subject, *body;
    const char *message_id;             /* "<...>" - identifies this message          */
    const char *in_reply_to;            /* Message-ID of the message being answered   */
    const char *references;             /* Message-IDs of the whole conversation      */
    const mime_att *atts;
    int natt;
} mime_spec;

int mime_header(const char *msg, size_t len, const char *name, char *out, size_t outn);
void mime_header_decoded(const char *msg, size_t len, const char *name, char *out, size_t outn);
void mime_parse(mime_msg *m, const char *msg, size_t len);
void mime_free(mime_msg *m);
char *mime_build(const mime_spec *s, size_t *outlen);
void mime_new_id(char *out, size_t n);
time_t mime_time(const char *date);   /* RFC 5322 Date -> time_t (0 if unknown) */

/* ---------- mailbox.c: mailbox operations built on the protocols ---------- */
#define MAX_ATT 20
#define MAX_ATT_TOTAL (10 * 1024 * 1024)
#define MAX_RCPT 50
#define MAX_BODY (1024 * 1024)

/* The signed-in user. addr is what is typed to sign in (alice@inlook.test). */
typedef struct { char user[64]; char addr[128]; char pass[128]; char name[128]; } creds_t;

typedef struct {
    char id[128];            /* IMAP UID, or local file id */
    char folder[16];
    char from[256], to[512], subject[256], date[64];
    char msgid[256], in_reply_to[256], references[2048];
    time_t when;
    int seen, answered, attach;
    int origin;              /* Trash only: folder it was deleted from (ORIGIN_*) */
    int unsent;              /* Local only: a message kept here because the server was unreachable */
    long size;
    int thread;              /* conversation number, set by thread_assign() */
} summary_t;

#define ORIGIN_INBOX  0
#define ORIGIN_SENT   1
#define ORIGIN_DRAFTS 2

/* A message being written. It lives in the Drafts folder on the server
 * while it is open, so it is never lost and every device can see it. */
typedef struct {
    char to[1024], cc[1024], bcc[1024], subject[512];
    sbuf body;
    mime_att att[MAX_ATT];
    int natt;
    char msgid[256], in_reply_to[256], references[2048];
    char uid[64];                          /* its copy in Drafts on the server ("" = none yet) */
    char reply_folder[16], reply_uid[64];  /* message being answered: gets \Answered on send */
    char local_id[128];                    /* copy kept on this computer while the server was down */
    int local_origin;                      /* editing a message from "Saved on this computer" */
    char *orig;                            /* editing a draft: the draft as it was, for Cancel */
    size_t orig_len;
    char orig_uid[64];
    int dirty;                             /* changed since the last save */
} draft_t;

typedef struct {
    long inbox_total, inbox_unseen, inbox_uidnext, drafts, trash;
} mb_status_t;

#define FOLDER_INBOX  "INBOX"
#define FOLDER_SENT   "Sent"
#define FOLDER_DRAFTS "Drafts"
#define FOLDER_TRASH  "Trash"
#define FOLDER_LOCAL  "Local"

void local_dir(const char *user, char *out, size_t n);
int mb_login(creds_t *c, char *err, size_t en);                                       /* 1 ok, 0 rejected, -1 error */
int mb_register(const char *addr, const char *pass, const char *name, char *err, size_t en); /* 1 ok, 0 rejected, -1 error */
int mb_check_address(const char *addr, char *err, size_t en);                         /* 1 free, 0 taken/invalid, -1 error */
int mb_status(const creds_t *c, mb_status_t *st, char *err, size_t en);
int mb_list(const creds_t *c, const char *folder, summary_t **out, int *n, char *err, size_t en);
char *mb_load(const creds_t *c, const char *folder, const char *id, int peek, size_t *len, char *err, size_t en);
int mb_set_seen(const creds_t *c, const char *folder, const char *id, int seen, char *err, size_t en);
int mb_trash(const creds_t *c, const char *folder, const char *id, char *err, size_t en);
int mb_restore(const creds_t *c, const char *id, char *dest, size_t dn, char *err, size_t en);
int mb_purge(const creds_t *c, const char *folder, const char *idset, char *err, size_t en);
int mb_delete_local(const creds_t *c, const char *id, char *err, size_t en);

/* "a@x, B <b@x>; c@x" -> addresses in rc[] (no duplicates) and a clean list in hdr.
 * -1 with the offending address in bad. */
int addr_list_parse(const char *in, char rc[][256], int *nr, int max, sbuf *hdr, char *bad, size_t bn);

void draft_init(draft_t *d);
void draft_free(draft_t *d);
int draft_empty(const draft_t *d);
void draft_from_message(draft_t *d, const char *raw, size_t len);
int mb_save_draft(const creds_t *c, draft_t *d, char *err, size_t en);
int mb_save_local(const creds_t *c, draft_t *d, char *err, size_t en);
int mb_discard_draft(const creds_t *c, draft_t *d, char *err, size_t en);
int mb_restore_original_draft(const creds_t *c, draft_t *d, char *err, size_t en);
int mb_send(const creds_t *c, draft_t *d, int *nrcpt, int *saved, char *err, size_t en);

/* ---------- thread.c: conversations ---------- */
void thread_assign(summary_t *a, int n);

/* ---------- ui.c: terminal input and output ---------- */
#define UI_EMPTY  -1   /* the user just pressed Enter */
#define UI_CLOSED -2   /* Ctrl-C or end of input */

extern int g_quit;     /* set when the program should end (Ctrl-C at a menu, or end of input) */

void ui_init(void);
void ui_compose_mode(void (*autosave)(void), int secs); /* NULL = leave compose mode */
int read_line(const char *prompt, char *buf, size_t n);  /* 1 = got a line, 0 = closed */
int read_menu(const char *prompt, int min, int max, int allow_empty);
int read_yes_no(const char *prompt, int def);            /* 1 yes, 0 no, UI_CLOSED */
int read_action(const char *prompt, const char *letters, int maxnum, int need_letter, char *act, int *num);
int read_password(const char *prompt, char *buf, size_t n);
int read_body(sbuf *body, size_t *pos);                  /* 0 ok, -1 closed */

void print_text(const char *s);
void print_cell(const char *s, int width);
void fmt_size(size_t n, char *out, size_t on);
void fmt_time(time_t t, const char *raw, const char *fmt, char *out, size_t n);
const char *friendly(const char *e, char *out, size_t n);
void addr_of(const char *s, char *out, size_t n);
void name_of(const char *s, char *out, size_t n);
int is_me(const creds_t *c, const char *addr);
const char *guess_type(const char *name);
int blocked_type(const char *name);
const char *folder_title(const char *folder);

#define LINE "--------------------------------------------------------------------"
#define DLINE "===================================================================="

/* ---------- compose.c: writing, replying, editing drafts ---------- */
typedef struct {
    summary_t *s;
    char *raw;
    size_t len;
    mime_msg mm;
    char from[512], to[2048], cc[2048], bcc[1024], subj[1024], date[128], replyto[512];
    char msgid[256], refs[2048];
} opened_t;

void compose_new(const creds_t *c);
void compose_respond(const creds_t *c, opened_t *o, int how);   /* 'r' reply, 'a' reply all, 'f' forward */
void compose_edit(const creds_t *c, const char *raw, size_t len, const char *uid, const char *local_id);
extern int g_autosave_secs;

#endif
