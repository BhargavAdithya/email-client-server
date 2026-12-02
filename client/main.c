/*
 * Inlook mail client - terminal, menu driven.
 *
 * The screens use everyday words (New email, Inbox, Drafts, Trash...). Behind
 * them every action is a real protocol exchange with the mail server:
 *   SMTP - sending           IMAP - Inbox, Sent, Drafts, Trash (server copy)
 *   POP3 - "Download Inbox to this computer" (local copy)
 * The client opens a fresh TCP connection for each action and closes it
 * afterwards, so a server restart or network glitch never leaves a stale
 * connection behind: the next action simply connects again.
 * Start with --trace to see every protocol line (C: client, S: server).
 *
 * Files: main.c (this: start, accounts, folders, reading), compose.c
 * (writing), ui.c (keyboard input and helpers), mailbox.c (mailbox actions),
 * proto.c (protocols), mime.c (message format), thread.c (conversations).
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>
#include <unistd.h>

char g_server[256] = "127.0.0.1";
int g_smtp_port = 2525, g_pop3_port = 1110, g_imap_port = 1143;
char g_domain[128] = "inlook.test";
char g_localdir[512] = "./localmail";
char g_dldir[512] = "./downloads";

/* ===================== reading ===================== */

static int open_msg(const creds_t *c, summary_t *s, int peek, opened_t *o, char *err, size_t en) {
    memset(o, 0, sizeof *o);
    o->s = s;
    if (!(o->raw = mb_load(c, s->folder, s->id, peek, &o->len, err, en))) return -1;
    mime_header_decoded(o->raw, o->len, "From", o->from, sizeof o->from);
    mime_header_decoded(o->raw, o->len, "To", o->to, sizeof o->to);
    mime_header_decoded(o->raw, o->len, "Cc", o->cc, sizeof o->cc);
    mime_header_decoded(o->raw, o->len, "Bcc", o->bcc, sizeof o->bcc);
    mime_header_decoded(o->raw, o->len, "Subject", o->subj, sizeof o->subj);
    mime_header_decoded(o->raw, o->len, "Reply-To", o->replyto, sizeof o->replyto);
    mime_header(o->raw, o->len, "Date", o->date, sizeof o->date);
    mime_header(o->raw, o->len, "Message-ID", o->msgid, sizeof o->msgid);
    mime_header(o->raw, o->len, "References", o->refs, sizeof o->refs);
    mime_parse(&o->mm, o->raw, o->len);
    return 0;
}

static void close_msg(opened_t *o) {
    if (o->raw) mime_free(&o->mm);
    free(o->raw);
    o->raw = NULL;
}

static void save_attachment(const creds_t *c, const mime_att *a, char *saved_path, size_t sn) {
    char dir[700], name[256], path[1100], sz[32];
    const char *dot;
    size_t i;
    int k;
    if (saved_path) saved_path[0] = '\0';
    if (blocked_type(a->name)) {
        printf("%s was not saved: program files are blocked for security.\n", a->name);
        return;
    }
    snprintf(dir, sizeof dir, "%s/%s", g_dldir, c->user);
    if (mkdir_p(dir) != 0) {
        printf("Cannot create the folder %s\n", dir);
        return;
    }
    /* never trust the sender's file name: no paths, no hidden files */
    snprintf(name, sizeof name, "%s", a->name);
    for (i = 0; name[i]; i++)
        if (name[i] == '/' || name[i] == '\\' || (unsigned char)name[i] < 32) name[i] = '_';
    if (name[0] == '.' || !name[0]) name[0] = '_';
    snprintf(path, sizeof path, "%s/%s", dir, name);
    dot = strrchr(name, '.');
    for (k = 1; access(path, F_OK) == 0 && k < 1000; k++) { /* never overwrite an existing file */
        if (dot) snprintf(path, sizeof path, "%s/%.*s(%d)%s", dir, (int)(dot - name), name, k, dot);
        else snprintf(path, sizeof path, "%s/%s(%d)", dir, name, k);
    }
    if (write_file_atomic(path, a->data, a->len) != 0) {
        printf("Could not write %s\n", path);
        return;
    }
    fmt_size(a->len, sz, sizeof sz);
    printf("Saved %s (%s)\n", path, sz);
    if (saved_path) snprintf(saved_path, sn, "%s", path);
}

enum { VIEW_MAIL, VIEW_LOCAL, VIEW_DRAFT, VIEW_TRASH };

typedef struct { int msg, att; } attref;

static const char *origin_name(int origin) {
    return origin == ORIGIN_SENT ? "Sent" : origin == ORIGIN_DRAFTS ? "Drafts" : "Inbox";
}

/* Move several messages to Trash, one IMAP command per folder. */
static int trash_messages(const creds_t *c, summary_t **list, int n, const int *pick, int *moved) {
    static const char *folders[] = {FOLDER_INBOX, FOLDER_SENT, FOLDER_DRAFTS};
    char err[600], fe[600];
    int f, i, k, ok = 1;
    *moved = 0;
    for (f = 0; f < 3; f++) {
        sbuf set;
        sb_init(&set);
        for (i = k = 0; i < n; i++)
            if (pick[i] && !strcmp(list[i]->folder, folders[f])) {
                sb_printf(&set, "%s%s", set.len ? "," : "", list[i]->id);
                k++;
            }
        if (k) {
            if (mb_trash(c, folders[f], set.data, err, sizeof err) == 0) *moved += k;
            else {
                printf("Could not delete from %s: %s\n", folder_title(folders[f]), friendly(err, fe, sizeof fe));
                ok = 0;
            }
        }
        sb_free(&set);
    }
    return ok;
}

/* Show one message or a whole conversation (oldest first) and offer the
 * actions that fit the folder. in_trash = messages of this conversation that
 * are in Trash (not shown). */
static void show_messages(const creds_t *c, summary_t **list, int n, int view, int in_trash) {
    opened_t *o = calloc((size_t)n, sizeof *o);
    attref refs[MIME_MAX_ATT * 8];
    char err[600], fe[600], when[64], sz[32], path[1100], prompt[400], letters[16];
    int i, j, nref = 0, nok = 0, done = 0;

    if (!o) return;
    for (i = 0; i < n; i++) {
        /* reading an unread Inbox message marks it read on the server (IMAP BODY[]) */
        int peek = !(view == VIEW_MAIL && !strcmp(list[i]->folder, FOLDER_INBOX) && !list[i]->seen);
        if (open_msg(c, list[i], peek, &o[i], err, sizeof err) != 0) printf("Cannot open a message: %s\n", friendly(err, fe, sizeof fe));
        else nok++;
    }
    if (!nok) {
        free(o);
        return;
    }

    printf("\n" DLINE "\n");
    if (n > 1) printf("Conversation: %s   (%d messages, oldest first)\n" DLINE "\n", o[n - 1].subj[0] ? o[n - 1].subj : "(no subject)", n);
    for (i = 0; i < n; i++) {
        if (!o[i].raw) continue;
        if (n > 1) printf("--- [%d] %s %.*s\n", i + 1, folder_title(list[i]->folder), (int)(60 - strlen(folder_title(list[i]->folder))), LINE);
        printf("From    : %s\n", o[i].from);
        printf("To      : %s\n", o[i].to);
        if (o[i].cc[0]) printf("Cc      : %s\n", o[i].cc);
        if (o[i].bcc[0]) printf("Bcc     : %s\n", o[i].bcc);
        fmt_time(list[i]->when, o[i].date, "%a %d %b %Y %H:%M", when, sizeof when);
        printf("Date    : %s\n", when);
        printf("Subject : %s\n", o[i].subj[0] ? o[i].subj : "(no subject)");
        if (view == VIEW_TRASH) printf("Deleted from: %s\n", origin_name(list[i]->origin));
        if (list[i]->unsent) printf("Status  : NOT SENT - kept on this computer because the server could not be reached\n");
        for (j = 0; j < o[i].mm.natt && nref < (int)(sizeof refs / sizeof refs[0]); j++) {
            refs[nref].msg = i;
            refs[nref].att = j;
            nref++;
            fmt_size(o[i].mm.att[j].len, sz, sizeof sz);
            printf("%s %d. %s  (%s, %s)\n", j ? "           " : "Attachment:", nref, o[i].mm.att[j].name, sz, o[i].mm.att[j].type);
        }
        printf(LINE "\n");
        print_text(o[i].mm.text);
        if (o[i].mm.text[0] && o[i].mm.text[strlen(o[i].mm.text) - 1] != '\n') printf("\n");
    }
    printf(LINE "\n");
    if (in_trash)
        printf("(%d more message%s of this conversation %s in Trash and %s not shown.)\n", in_trash, in_trash == 1 ? "" : "s",
               in_trash == 1 ? "is" : "are", in_trash == 1 ? "is" : "are");

    while (!done && !g_quit) {
        int k = n - 1, num = 0, r, unsent = view == VIEW_LOCAL && list[0]->unsent;
        char act = 0;
        const char *att = nref ? "[s] Save attachment  [o] Open attachment  " : "";
        printf("\n");
        if (view == VIEW_MAIL) {
            printf("[r] Reply  [a] Reply all  [f] Forward  %s[v] View source  [u] Mark unread\n"
                   "[d] Delete a message%s  [b] Back\n", att, n > 1 ? "  [c] Delete the whole conversation" : "");
            snprintf(letters, sizeof letters, "rafvud%s%sb", nref ? "so" : "", n > 1 ? "c" : "");
        } else if (view == VIEW_LOCAL) {
            printf("%s[r] Reply  [a] Reply all  [f] Forward  %s[v] View source  [d] Delete from this computer  [b] Back\n",
                   unsent ? "[e] Edit and send  " : "", att);
            snprintf(letters, sizeof letters, "rafvdb%s%s", nref ? "so" : "", unsent ? "e" : "");
        } else if (view == VIEW_DRAFT) {
            printf("[e] Edit and send  %s[v] View source  [d] Delete draft  [b] Back\n", nref ? "[s] Save attachment  " : "");
            snprintf(letters, sizeof letters, "evdb%s", nref ? "s" : "");
        } else {
            printf("[r] Restore  [p] Delete permanently  %s[v] View source  [b] Back\n", nref ? "[s] Save attachment  " : "");
            snprintf(letters, sizeof letters, "rpvb%s", nref ? "s" : "");
        }
        if (n > 1) printf("Add a message number to act on an earlier message, e.g. 'r 1' (default: the latest, [%d]).\n", n);
        snprintf(prompt, sizeof prompt, "Action (Enter = back): ");
        r = read_action(prompt, letters, n > nref ? n : nref, 1, &act, &num);
        if (r != 1 || act == 'b') break;
        if (act != 's' && act != 'o' && num) {
            if (num > n) {
                printf("There is no message [%d]; choose 1-%d.\n", num, n);
                continue;
            }
            k = num - 1;
        }
        while (k > 0 && !o[k].raw) k--;
        if (!o[k].raw) break;

        if (act == 'v') {
            printf("\n----- message source as stored on the server (%zu bytes) -----\n", o[k].len);
            print_text(o[k].raw);
            printf("\n----- end of message source -----\n");
        } else if (act == 's' || act == 'o') {
            int a = num;
            if (!a && nref == 1) a = 1;
            if (!a) {
                char x;
                r = read_action(act == 's' ? "Attachment number to save (a = all, Enter = cancel): "
                                           : "Attachment number to open (Enter = cancel): ",
                                act == 's' ? "a" : "", nref, 0, &x, &a);
                if (r == UI_CLOSED) break;
                if (r == UI_EMPTY) continue;
                if (x == 'a') {
                    for (j = 0; j < nref; j++) save_attachment(c, &o[refs[j].msg].mm.att[refs[j].att], NULL, 0);
                    continue;
                }
            }
            if (a < 1 || a > nref) {
                printf("There is no attachment %d; choose 1-%d.\n", a, nref);
                continue;
            }
            {
                mime_att *at = &o[refs[a - 1].msg].mm.att[refs[a - 1].att];
                if (act == 'o' && !strncasecmp(at->type, "text/", 5) && at->len < 200000) {
                    printf("\n----- %s -----\n%.*s\n----- end of %s -----\n", at->name, (int)at->len, (const char *)at->data, at->name);
                } else {
                    save_attachment(c, at, path, sizeof path);
                    if (act == 'o' && path[0]) printf("This is a %s file; open it with a program for that type.\n", at->type);
                }
            }
        } else if ((view == VIEW_MAIL || view == VIEW_LOCAL) && (act == 'r' || act == 'a' || act == 'f')) {
            compose_respond(c, &o[k], act);
            done = 1;
        } else if (view == VIEW_MAIL && act == 'u') {
            sbuf set;
            sb_init(&set);
            for (i = 0; i < n; i++)
                if (o[i].raw && !strcmp(list[i]->folder, FOLDER_INBOX) && (num == 0 || i == k))
                    sb_printf(&set, "%s%s", set.len ? "," : "", list[i]->id);
            if (!set.len) printf("Only received messages can be marked unread.\n");
            else if (mb_set_seen(c, FOLDER_INBOX, set.data, 0, err, sizeof err) == 0) {
                printf("Marked as unread.\n");
                done = 1;
            } else printf("Failed: %s\n", friendly(err, fe, sizeof fe));
            sb_free(&set);
        } else if (view == VIEW_MAIL && act == 'd') {
            /* Delete ONE message: only that message moves to Trash, only in
             * this mailbox. The rest of the conversation stays. */
            int pick[256] = {0}, moved;
            if (n > 1 && !num) {
                int w;
                snprintf(prompt, sizeof prompt, "Which message do you want to delete? Number 1-%d (Enter = cancel): ", n);
                w = read_menu(prompt, 1, n, 1);
                if (w == UI_CLOSED) break;
                if (w == UI_EMPTY) continue;
                k = w - 1;
            }
            if (k >= 256) continue;
            pick[k] = 1;
            if (trash_messages(c, list, n, pick, &moved) && moved) {
                printf("Message [%d] moved to Trash.%s\n", k + 1,
                       n > 1 ? " The other messages of the conversation are not affected." : "");
                done = 1;
            }
        } else if (view == VIEW_MAIL && act == 'c') {
            /* Delete the WHOLE conversation: every message shown here, received
             * and sent, moves to Trash (as in Gmail). Each can be restored. */
            int pick[256] = {0}, moved, rec = 0, snt = 0;
            char q[200];
            for (i = 0; i < n && i < 256; i++)
                if (o[i].raw) {
                    pick[i] = 1;
                    if (!strcmp(list[i]->folder, FOLDER_SENT)) snt++;
                    else rec++;
                }
            snprintf(q, sizeof q, "Delete the whole conversation? All %d messages (%d received, %d sent) move to Trash. (y/n) [n]: ",
                     rec + snt, rec, snt);
            r = read_yes_no(q, 0);
            if (r == UI_CLOSED) break;
            if (!r) continue;
            trash_messages(c, list, n, pick, &moved);
            if (moved) printf("Moved %d message%s to Trash. You can restore them from Trash.\n", moved, moved == 1 ? "" : "s");
            done = 1;
        } else if (view == VIEW_LOCAL && act == 'd') {
            r = read_yes_no("Delete this copy from this computer? It cannot be restored. (y/n) [n]: ", 0);
            if (r == UI_CLOSED) break;
            if (!r) continue;
            if (mb_delete_local(c, list[k]->id, err, sizeof err) == 0) printf("Deleted from this computer.\n");
            else printf("Could not delete: %s\n", friendly(err, fe, sizeof fe));
            done = 1;
        } else if (view == VIEW_LOCAL && act == 'e') {
            compose_edit(c, o[k].raw, o[k].len, NULL, list[k]->id);
            done = 1;
        } else if (view == VIEW_DRAFT && act == 'd') {
            if (mb_trash(c, FOLDER_DRAFTS, list[k]->id, err, sizeof err) == 0) printf("Draft moved to Trash.\n");
            else printf("Could not delete: %s\n", friendly(err, fe, sizeof fe));
            done = 1;
        } else if (view == VIEW_DRAFT && act == 'e') {
            compose_edit(c, o[k].raw, o[k].len, list[k]->id, NULL);
            done = 1;
        } else if (view == VIEW_TRASH && act == 'r') {
            char dest[32];
            if (mb_restore(c, list[k]->id, dest, sizeof dest, err, sizeof err) == 0) printf("Restored to %s.\n", folder_title(dest));
            else printf("Could not restore: %s\n", friendly(err, fe, sizeof fe));
            done = 1;
        } else if (view == VIEW_TRASH && act == 'p') {
            r = read_yes_no("Delete permanently? The server erases it and it cannot be undone. (y/n) [n]: ", 0);
            if (r == UI_CLOSED) break;
            if (!r) continue;
            if (mb_purge(c, FOLDER_TRASH, list[k]->id, err, sizeof err) == 0) printf("Deleted permanently.\n");
            else printf("Could not delete: %s\n", friendly(err, fe, sizeof fe));
            done = 1;
        }
    }
    for (i = 0; i < n; i++) close_msg(&o[i]);
    free(o);
}

/* ===================== folders ===================== */

static void print_row_head(const char *who) {
    printf("  #  St @  %-24s  %-36s  %s\n", who, "Subject", "Date");
}

static void print_row(int num, char status, int attach, const char *who, const char *subj, int count, const summary_t *s) {
    char d[32], sub[300];
    fmt_time(s->when, s->date, "%d %b %H:%M", d, sizeof d);
    if (count > 1) snprintf(sub, sizeof sub, "(%d) %.250s", count, subj[0] ? subj : "(no subject)");
    else snprintf(sub, sizeof sub, "%.250s", subj[0] ? subj : "(no subject)");
    printf("%3d  %c  %c  ", num, status, attach ? '@' : ' ');
    print_cell(who, 24);
    printf("  ");
    print_cell(sub, 36);
    printf("  %s\n", d);
}

typedef struct { int thread, latest, unread, count, attach; } conv_t;

/* How deep in its conversation a message is: a reply lists every earlier
 * message in References, so it always has more entries than what it answers. */
static int depth(const summary_t *s) {
    int d = 0;
    const char *p;
    for (p = s->references; *p; p++)
        if (*p == '<') d++;
    return d ? d : s->in_reply_to[0] != '\0';
}

/* Order by Date; messages sent in the same second are ordered by depth. */
static int cmp_time(const summary_t *a, const summary_t *b) {
    if (a->when != b->when) return a->when < b->when ? -1 : 1;
    return depth(a) - depth(b);
}

static summary_t *g_sort_all;
static int cmp_conv(const void *a, const void *b) { /* newest conversation first */
    int x = ((const conv_t *)a)->latest, y = ((const conv_t *)b)->latest;
    time_t tx = g_sort_all[x].when, ty = g_sort_all[y].when;
    if (tx != ty) return tx < ty ? 1 : -1;
    return x - y; /* same second: the folder lists newer arrivals (higher UID) first */
}

static int cmp_when_asc(const void *a, const void *b) {
    return cmp_time(*(summary_t *const *)a, *(summary_t *const *)b);
}

/* Messages of one conversation in Inbox and Sent, oldest first. A message
 * sent to myself is in both folders; it is shown once. Messages of the
 * conversation that are in Trash are only counted (*in_trash). */
static int conversation_members(summary_t *all, int na, int thread, summary_t **out, int *in_trash) {
    int i, j, n = 0;
    *in_trash = 0;
    for (i = 0; i < na; i++) {
        int dup = 0;
        if (all[i].thread != thread) continue;
        if (!strcmp(all[i].folder, FOLDER_TRASH)) {
            (*in_trash)++;
            continue;
        }
        for (j = 0; j < n && all[i].msgid[0]; j++)
            if (!strcmp(out[j]->msgid, all[i].msgid)) {
                dup = 1;
                if (!strcmp(all[i].folder, FOLDER_INBOX)) out[j] = &all[i]; /* prefer the received copy */
            }
        if (!dup) out[n++] = &all[i];
    }
    qsort(out, (size_t)n, sizeof *out, cmp_when_asc);
    return n;
}

/* Inbox and Sent, grouped into conversations. Trash is read too, only to
 * link a conversation whose middle message was deleted and to say how many
 * of its messages are in Trash; deleted messages are never shown here. */
static void conversation_folder(const creds_t *c, const char *folder) {
    static const char *src[3] = {FOLDER_INBOX, FOLDER_SENT, FOLDER_TRASH};
    char err[600], fe[600], prompt[64];
    int sent = !strcmp(folder, FOLDER_SENT);
    while (!g_quit) {
        summary_t *part[3] = {NULL, NULL, NULL}, *all, **members;
        conv_t *conv;
        int np[3] = {0, 0, 0}, na = 0, nc = 0, i, j, k, f, unread = 0, num, trash_n;
        char act;

        for (f = 0; f < 3; f++)
            if (mb_list(c, src[f], &part[f], &np[f], err, sizeof err) != 0) {
                printf("Cannot open %s: %s\n", folder_title(folder), friendly(err, fe, sizeof fe));
                for (f = 0; f < 3; f++) free(part[f]);
                return;
            }
        for (f = 0; f < 3; f++) na += np[f];
        all = malloc((size_t)(na ? na : 1) * sizeof *all);
        conv = calloc((size_t)(na ? na : 1), sizeof *conv);
        members = malloc((size_t)(na ? na : 1) * sizeof *members);
        if (!all || !conv || !members) {
            for (f = 0; f < 3; f++) free(part[f]);
            free(all), free(conv), free(members);
            return;
        }
        for (f = 0, k = 0; f < 3; f++) {
            if (np[f]) memcpy(all + k, part[f], (size_t)np[f] * sizeof *all);
            k += np[f];
            free(part[f]);
        }
        thread_assign(all, na);

        for (i = 0; i < na; i++) { /* one row per conversation that has mail in this folder */
            if (strcmp(all[i].folder, folder) != 0) continue;
            for (j = 0; j < nc && conv[j].thread != all[i].thread; j++) { }
            if (j == nc) {
                conv[nc].thread = all[i].thread;
                conv[nc].latest = i;
                nc++;
            }
            if (cmp_time(&all[i], &all[conv[j].latest]) > 0) conv[j].latest = i;
            if (!all[i].seen) conv[j].unread++;
            if (all[i].attach) conv[j].attach = 1;
        }
        for (j = 0; j < nc; j++) {
            conv[j].count = conversation_members(all, na, conv[j].thread, members, &trash_n);
            if (conv[j].unread) unread++;
        }
        g_sort_all = all;
        if (nc) qsort(conv, (size_t)nc, sizeof *conv, cmp_conv);

        printf("\n=========== %s : %d conversation%s", folder_title(folder), nc, nc == 1 ? "" : "s");
        if (unread) printf(", %d unread", unread);
        printf(" ===========\n");
        if (!nc) {
            printf("No messages.\n");
        } else {
            print_row_head(sent ? "To" : "From");
            for (j = 0; j < nc; j++) {
                summary_t *s = &all[conv[j].latest];
                char who[300];
                name_of(sent ? s->to : s->from, who, sizeof who);
                print_row(j + 1, conv[j].unread ? 'N' : s->answered ? 'R' : ' ', conv[j].attach, who, s->subject,
                          conv[j].count, s);
            }
            printf("(N = unread, R = replied, @ = attachment, (3) = messages in the conversation)\n");
        }
        snprintf(prompt, sizeof prompt, "Open conversation 1-%d (Enter = back): ", nc);
        if (!nc || read_action(prompt, "", nc, 0, &act, &num) != 1) {
            free(all), free(conv), free(members);
            return;
        }
        k = conversation_members(all, na, conv[num - 1].thread, members, &trash_n);
        show_messages(c, members, k, VIEW_MAIL, trash_n);
        free(all), free(conv), free(members);
    }
}

/* Drafts, Trash and the copies saved on this computer: a simple list. */
static void list_folder(const creds_t *c, const char *folder) {
    char err[600], fe[600], q[200];
    int view = !strcmp(folder, FOLDER_DRAFTS) ? VIEW_DRAFT : !strcmp(folder, FOLDER_TRASH) ? VIEW_TRASH : VIEW_LOCAL;
    while (!g_quit) {
        summary_t *list, *one;
        int n, i, num, r;
        char act;
        if (mb_list(c, folder, &list, &n, err, sizeof err) != 0) {
            printf("Cannot open %s: %s\n", folder_title(folder), friendly(err, fe, sizeof fe));
            return;
        }
        printf("\n=========== %s : %d message%s ===========\n", folder_title(folder), n, n == 1 ? "" : "s");
        if (view == VIEW_LOCAL)
            printf("(Copies stored on this computer, readable without the server. U = not sent yet.)\n");
        if (view == VIEW_TRASH) printf("(Deleted messages stay here until you delete them permanently or empty Trash.)\n");
        if (!n) {
            printf("No messages.\n");
            free(list);
            return;
        }
        print_row_head(view == VIEW_DRAFT ? "To" : "From");
        for (i = 0; i < n; i++) {
            char who[300];
            char st = view == VIEW_TRASH ? origin_name(list[i].origin)[0] : list[i].unsent ? 'U' : list[i].seen ? ' ' : 'N';
            if (view == VIEW_DRAFT || list[i].unsent) name_of(list[i].to[0] ? list[i].to : "(no recipient)", who, sizeof who);
            else name_of(list[i].from, who, sizeof who);
            print_row(i + 1, st, list[i].attach, who, list[i].subject, 1, &list[i]);
        }
        if (view == VIEW_TRASH) printf("(St = folder it was deleted from: I = Inbox, S = Sent, D = Drafts)\n");
        snprintf(q, sizeof q, "Open message 1-%d%s (Enter = back): ", n, view == VIEW_TRASH ? ", or [e] Empty Trash" : "");
        r = read_action(q, view == VIEW_TRASH ? "e" : "", n, 0, &act, &num);
        if (r != 1) {
            free(list);
            return;
        }
        if (act == 'e') {
            snprintf(q, sizeof q, "Permanently delete all %d message%s in Trash? This cannot be undone. (y/n) [n]: ", n,
                     n == 1 ? "" : "s");
            if (read_yes_no(q, 0) == 1) {
                if (mb_purge(c, FOLDER_TRASH, "1:*", err, sizeof err) == 0) printf("Trash is empty.\n");
                else printf("Could not empty Trash: %s\n", friendly(err, fe, sizeof fe));
            }
        } else if (num) {
            one = &list[num - 1];
            show_messages(c, &one, 1, view, 0);
        }
        free(list);
    }
}

/* ===================== download (POP3) ===================== */

static void download_inbox(const creds_t *c) {
    char dir[700], err[600], fe[600];
    int keep, dl, del, total;
    local_dir(c->user, dir, sizeof dir);
    printf("\n----- Download Inbox to this computer (POP3) -----\n");
    printf("New Inbox messages are copied to %s so you can read them without the server.\n", dir);
    printf("If you do not keep them on the server, they are removed from the server Inbox\n"
           "(on every device) once the download has finished.\n");
    keep = read_yes_no("Keep the messages on the server as well? (y/n) [y]: ", 1);
    if (keep == UI_CLOSED) return;
    if (pop3_download(c->addr, c->pass, dir, keep, &dl, &del, &total, err, sizeof err) != 0) {
        printf("Download failed: %s\n", friendly(err, fe, sizeof fe));
        printf("Nothing was removed from the server (POP3 deletes only when the session ends normally).\n");
        return;
    }
    printf("\nDownloaded %d new message%s (%d in the Inbox).\n", dl, dl == 1 ? "" : "s", total);
    if (!keep && del) printf("%d message%s removed from the server; they are now only on this computer.\n", del, del == 1 ? "" : "s");
    printf("Open 'Saved on this computer' to read them.\n");
}

/* ===================== menus ===================== */

static void user_menu(const creds_t *c) {
    long last_uidnext = -1;
    while (!g_quit) {
        mb_status_t st;
        char err[600], fe[600], cnt[32];
        int choice;
        /* Folder counters come from the server each time (IMAP STATUS), so
         * changes made on another device show up here too. */
        int have = mb_status(c, &st, err, sizeof err) == 0;
        printf("\n================ Inlook Mail : %s <%s> ================\n", c->name, c->addr);
        if (!have) {
            printf("(!) %s\n", friendly(err, fe, sizeof fe));
            printf("    You are still signed in; nothing is lost. Press Enter to try again.\n");
        }
        if (have && last_uidnext > 0 && st.inbox_uidnext > last_uidnext) printf(">>> New mail has arrived in your Inbox.\n");
        if (have) last_uidnext = st.inbox_uidnext;
        printf("1. New email\n");
        if (have && st.inbox_unseen > 0) snprintf(cnt, sizeof cnt, "(%ld unread)", st.inbox_unseen);
        else cnt[0] = '\0';
        printf("2. Inbox      %s\n", cnt);
        printf("3. Sent\n");
        if (have && st.drafts > 0) snprintf(cnt, sizeof cnt, "(%ld)", st.drafts);
        else cnt[0] = '\0';
        printf("4. Drafts     %s\n", cnt);
        if (have && st.trash > 0) snprintf(cnt, sizeof cnt, "(%ld)", st.trash);
        else cnt[0] = '\0';
        printf("5. Trash      %s\n", cnt);
        printf("6. Saved on this computer\n");
        printf("7. Download Inbox to this computer\n");
        printf("0. Sign out\n");
        choice = read_menu("Choose 0-7 (Enter = check for new mail): ", 0, 7, 1);
        switch (choice) {
        case 1: compose_new(c); break;
        case 2: conversation_folder(c, FOLDER_INBOX); break;
        case 3: conversation_folder(c, FOLDER_SENT); break;
        case 4: list_folder(c, FOLDER_DRAFTS); break;
        case 5: list_folder(c, FOLDER_TRASH); break;
        case 6: list_folder(c, FOLDER_LOCAL); break;
        case 7: download_inbox(c); break;
        case 0: printf("Signed out.\n"); return;
        default: break; /* Enter: show the menu again with fresh counters */
        }
    }
}

static void trim(char *s) {
    size_t n = strlen(s), i = 0;
    while (n && s[n - 1] == ' ') s[--n] = '\0';
    while (s[i] == ' ') i++;
    if (i) memmove(s, s + i, n - i + 1);
}

/* Ask for an address of this mail system (alice@inlook.test).
 * 1 = valid address in out, 0 = cancelled (empty line) or closed. */
static int ask_own_address(const char *prompt, char *out, size_t n) {
    char buf[300], u[64], dom[256];
    for (;;) {
        if (!read_line(prompt, buf, sizeof buf)) return 0;
        trim(buf);
        str_lower(buf);
        if (!buf[0]) return 0;
        if (!strchr(buf, '@')) {
            printf("  Please type the whole address including @%s, for example %s@%s\n", g_domain,
                   valid_username(buf) ? buf : "alice", g_domain);
        } else if (!valid_email(buf) || !split_email(buf, u, sizeof u, dom, sizeof dom)) {
            printf("  '%s' is not a valid email address. Example: alice@%s\n", buf, g_domain);
        } else if (strcmp(dom, g_domain) != 0) {
            printf("  This mail server only has addresses ending in @%s.\n", g_domain);
        } else if (!valid_username(u)) {
            printf("  The part before @ may use a-z, 0-9, '.', '_' and '-' (1-%d characters), must start with a letter\n"
                   "  or digit, and must not end with '.' or contain '..'.\n", USERNAME_MAX);
        } else {
            snprintf(out, n, "%s", buf);
            return 1;
        }
    }
}

static void register_user(void) {
    char name[NAME_MAX_LEN + 4], addr[300], p[PASSWORD_MAX + 4], p2[PASSWORD_MAX + 4], err[600], fe[600];
    const char *why;
    int rc;
    printf("\n----- Create an account -----\n");
    printf("You will choose: 1) your name  2) your email address  3) a password.\n");
    printf("Press Enter on an empty line at any step to cancel.\n");

    printf("\nStep 1 of 3 - Your name, as people will see it (e.g. Alice Smith)\n");
    for (;;) {
        if (!read_line("  Name: ", name, sizeof name)) return;
        trim(name);
        if (!name[0]) goto cancelled;
        if (valid_display_name(name, &why)) break;
        printf("  %s\n", why);
    }

    printf("\nStep 2 of 3 - Your email address. It must end with @%s, e.g. %s@%s\n", g_domain, "alice", g_domain);
    for (;;) {
        if (!ask_own_address("  Email address: ", addr, sizeof addr)) goto cancelled;
        rc = mb_check_address(addr, err, sizeof err); /* ask the server whether it is still free */
        if (rc == 1) {
            printf("  %s is available.\n", addr);
            break;
        }
        if (rc < 0) {
            printf("  %s\n", friendly(err, fe, sizeof fe));
            return;
        }
        printf("  %s is already registered. Please choose another address.\n", addr);
    }

    printf("\nStep 3 of 3 - Password: %d-%d characters with at least one letter and one digit.\n", PASSWORD_MIN, PASSWORD_MAX);
    printf("  (What you type is not shown.)\n");
    for (;;) {
        if (!read_password("  Choose a password: ", p, sizeof p)) return;
        if (!p[0]) goto cancelled;
        if (!valid_password(p, &why)) {
            printf("  %s\n", why);
            continue;
        }
        if (!read_password("  Type it again to confirm: ", p2, sizeof p2)) return;
        if (!strcmp(p, p2)) break;
        printf("  The two passwords do not match. Please try again.\n");
    }

    rc = mb_register(addr, p, name, err, sizeof err);
    memset(p, 0, sizeof p);
    memset(p2, 0, sizeof p2);
    if (rc == 1) printf("\nAccount created: %s <%s>\nYou can now sign in (option 2).\n", name, addr);
    else printf("\nCould not create the account: %s\n", friendly(err, fe, sizeof fe));
    return;
cancelled:
    printf("  Account creation cancelled.\n");
}

static void login_user(void) {
    creds_t c;
    char err[600], fe[600];
    int rc, tries;
    printf("\n----- Sign in -----\n");
    printf("Press Enter on an empty line to go back.\n");
    for (tries = 1; tries <= 3; tries++) {
        memset(&c, 0, sizeof c);
        if (!ask_own_address("Email address: ", c.addr, sizeof c.addr)) return;
        if (!read_password("Password: ", c.pass, sizeof c.pass) || !c.pass[0]) return;
        rc = mb_login(&c, err, sizeof err);
        if (rc == 1) {
            printf("Welcome, %s <%s>\n", c.name, c.addr);
            user_menu(&c);
            memset(&c, 0, sizeof c); /* forget the password */
            return;
        }
        if (rc < 0) {
            printf("%s\n", friendly(err, fe, sizeof fe));
            return;
        }
        printf("Incorrect email address or password.%s\n",
               tries < 3 ? " Please try again." : " Returning to the start menu.");
        if (tries == 1) printf("(For security the server does not say which of the two is wrong.)\n");
    }
    memset(&c, 0, sizeof c);
}

static void usage(const char *p) {
    fprintf(stderr,
            "Usage: %s [--server HOST] [options]\n"
            "  --server HOST       mail server name or IP address  (default 127.0.0.1 = this machine)\n"
            "  --smtp-port N       (default 2525)\n"
            "  --pop3-port N       (default 1110)\n"
            "  --imap-port N       (default 1143)\n"
            "  --domain D          mail domain              (default inlook.test)\n"
            "  --local DIR         downloaded copies        (default ./localmail)\n"
            "  --downloads DIR     saved attachments        (default ./downloads)\n"
            "  --autosave N        draft auto-save, seconds (default 30)\n"
            "  --trace             show the SMTP/IMAP/POP3 conversation (C: client, S: server)\n",
            p);
}

int main(int argc, char **argv) {
    int i;
    g_log_enabled = 0; /* the protocol trace is for explaining the system: --trace */
    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        long num;
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(argv[0]);
            return 0;
        }
        if (!strcmp(a, "--trace")) {
            g_log_enabled = g_trace = 1;
            continue;
        }
        if (!v || !*v) {
            usage(argv[0]);
            return 1;
        }
        if (!strcmp(a, "--server")) snprintf(g_server, sizeof g_server, "%s", v);
        else if (!strcmp(a, "--domain")) snprintf(g_domain, sizeof g_domain, "%s", v);
        else if (!strcmp(a, "--local")) snprintf(g_localdir, sizeof g_localdir, "%s", v);
        else if (!strcmp(a, "--downloads")) snprintf(g_dldir, sizeof g_dldir, "%s", v);
        else if (!strcmp(a, "--smtp-port") || !strcmp(a, "--pop3-port") || !strcmp(a, "--imap-port")) {
            if (!parse_int(v, 1, 65535, &num)) {
                fprintf(stderr, "%s needs a port number between 1 and 65535, not '%s'\n", a, v);
                return 1;
            }
            if (a[2] == 's') g_smtp_port = (int)num;
            else if (a[2] == 'p') g_pop3_port = (int)num;
            else g_imap_port = (int)num;
        } else if (!strcmp(a, "--autosave")) {
            if (!parse_int(v, 5, 3600, &num)) {
                fprintf(stderr, "--autosave needs a number of seconds between 5 and 3600, not '%s'\n", v);
                return 1;
            }
            g_autosave_secs = (int)num;
        } else {
            usage(argv[0]);
            return 1;
        }
        i++;
    }
    str_lower(g_domain);
    ui_init();

    printf("====================================================\n");
    printf("   INLOOK MAIL\n");
    printf("   Mail server : %s (SMTP %d, IMAP %d, POP3 %d)\n", g_server, g_smtp_port, g_imap_port, g_pop3_port);
    printf("   Addresses   : name@%s\n", g_domain);
    printf("====================================================\n");

    while (!g_quit) {
        int choice;
        printf("\n1. Create an account\n2. Sign in\n0. Exit\n");
        choice = read_menu("Choose 0-2: ", 0, 2, 0);
        if (choice == 1) register_user();
        else if (choice == 2) login_user();
        else if (choice == 0) break;
    }
    printf("Goodbye.\n");
    return 0;
}
