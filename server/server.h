#ifndef SERVER_H
#define SERVER_H

#include "util.h"
#include "net.h"

#define F_SEEN        1
#define F_DELETED     2
#define F_ANSWERED    4
#define F_DRAFT       8
#define F_FROM_SENT   16   /* keyword $FromSent: Restore from Trash goes to Sent     */
#define F_FROM_DRAFTS 32   /* keyword $FromDrafts: Restore from Trash goes to Drafts */
#define FLAG_LIST "\\Seen \\Answered \\Deleted \\Draft $FromSent $FromDrafts"

extern char g_domain[128];
extern char g_datadir[512];

/* store.c - accounts and mailboxes on disk */
int store_init(void);
int user_exists(const char *u);
int user_check(const char *u, const char *p);
int user_add(const char *u, const char *p);   /* 0 ok, 1 exists, 2 invalid, -1 I/O */
const char *folder_canon(const char *name);   /* "INBOX" / "Sent" / "Drafts" / "Trash" / NULL */
int store_list(const char *u, const char *f, unsigned **uids);
int store_add(const char *u, const char *f, const char *data, size_t len, int flags, unsigned *uid_out);
char *store_read(const char *u, const char *f, unsigned uid, size_t *len);
long store_size(const char *u, const char *f, unsigned uid);
int store_get_flags(const char *u, const char *f, unsigned uid);
void store_set_flags(const char *u, const char *f, unsigned uid, int flags);
void flags_str(int flags, char *out, size_t n);
int flags_parse(const char *s);
int store_copy(const char *u, const char *from, unsigned uid, const char *to, unsigned *newuid);
int store_delete(const char *u, const char *f, unsigned uid);
unsigned store_uidvalidity(const char *u, const char *f);
unsigned store_uidnext(const char *u, const char *f);
void user_dir(const char *u, char *out, size_t n);

/* protocol handlers (one forked process per connection) */
void handle_smtp(int fd, const char *peer);
void handle_pop3(int fd, const char *peer);
void handle_imap(int fd, const char *peer);

#endif
