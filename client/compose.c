/*
 * Writing email: New email, Reply, Reply all, Forward and editing a draft.
 *
 * A new message is entered in four numbered steps (recipients, subject,
 * text, attachments). After that - and straight away when a draft is
 * reopened - the review screen shows the whole message and a numbered menu:
 * send it, save it, change any part of it, or throw it away / cancel.
 *
 * While the compose screen is open the message is kept in Drafts on the
 * server (auto-save every 30 s, and whenever the screen is closed), so
 * closing the window, Ctrl-C or a dropped connection never loses work. If
 * the server cannot be reached, the message is kept on this computer instead.
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>

int g_autosave_secs = 30;

enum { MODE_NEW, MODE_REPLY, MODE_FORWARD, MODE_EDIT };

/* the message being written, for the auto-save timer */
static const creds_t *g_ac;
static draft_t *g_ad;
static size_t g_saved_body_len;

/* ===================== saving ===================== */

/* Save to Drafts on the server; if the server is unreachable, save on this
 * computer. final = 1 when the compose screen is being closed.
 * Returns 0 saved on the server, 1 saved locally, -1 not saved. */
static int save_draft_any(const creds_t *c, draft_t *d, int final, int quiet) {
    char err[600], fe[600], e2[600];
    if (mb_save_draft(c, d, err, sizeof err) == 0) {
        g_saved_body_len = d->body.len;
        /* a temporary local copy is no longer needed once the server has it */
        if (d->local_id[0] && (final || !d->local_origin)) {
            mb_delete_local(c, d->local_id, e2, sizeof e2);
            d->local_id[0] = '\0';
        }
        return 0;
    }
    if (mb_save_local(c, d, e2, sizeof e2) == 0) {
        d->dirty = 0;
        g_saved_body_len = d->body.len;
        if (!quiet)
            printf("  %s\n  The message was saved on this computer instead (see 'Saved on this computer', marked U).\n",
                   friendly(err, fe, sizeof fe));
        return 1;
    }
    printf("  Could not save the message: %s (%s)\n", friendly(err, fe, sizeof fe), e2);
    return -1;
}

/* Called by ui.c every few seconds while the user is typing. */
static void autosave(void) {
    char hm[16];
    time_t t = time(NULL);
    int r;
    if (!g_ad) return;
    if (g_ad->body.len != g_saved_body_len) g_ad->dirty = 1;
    if (!g_ad->dirty || draft_empty(g_ad)) return;
    strftime(hm, sizeof hm, "%H:%M:%S", localtime(&t));
    r = save_draft_any(g_ac, g_ad, 0, 1);
    if (r == 0) printf("\n   (Draft saved automatically at %s)\n", hm);
    else if (r == 1) printf("\n   (Mail server not reachable: draft saved on this computer at %s)\n", hm);
}

/* ===================== asking for each part ===================== */

/* Every address must look like name@domain and belong to this mail domain. */
static int check_addresses(const char *in, sbuf *clean, char *why, size_t wn) {
    char rc[MAX_RCPT][256], bad[300], u[64], dom[256];
    int nr = 0, i;
    sb_clear(clean);
    if (addr_list_parse(in, rc, &nr, MAX_RCPT, clean, bad, sizeof bad) < 0) {
        if (!strncmp(bad, "too many", 8)) snprintf(why, wn, "There are %s.", bad);
        else snprintf(why, wn, "'%.200s' is not a valid email address (example: bob@%s).", bad, g_domain);
        return 0;
    }
    for (i = 0; i < nr; i++) {
        if (!split_email(rc[i], u, sizeof u, dom, sizeof dom) || strcmp(dom, g_domain) != 0) {
            snprintf(why, wn, "'%.200s' is outside @%.60s. This mail server only delivers to @%.60s addresses.", rc[i], g_domain,
                     g_domain);
            return 0;
        }
    }
    return 1;
}

static void shown(const char *val, char *out, size_t n) {
    if (strlen(val) > 50) snprintf(out, n, "%.47s...", val);
    else snprintf(out, n, "%s", val);
}

/* Ask for a list of addresses. Enter keeps the value shown in [brackets],
 * '-' clears it. Returns 0 if the compose screen was closed. */
static int ask_addresses(draft_t *d, const char *label, char *val, size_t n, int required) {
    char buf[1024], prompt[200], cur[64], why[400];
    sbuf clean;
    sb_init(&clean);
    for (;;) {
        shown(val, cur, sizeof cur);
        if (val[0]) snprintf(prompt, sizeof prompt, "  %s [%s]: ", label, cur);
        else snprintf(prompt, sizeof prompt, "  %s: ", label);
        if (!read_line(prompt, buf, sizeof buf)) {
            sb_free(&clean);
            return 0;
        }
        while (buf[0] == ' ') memmove(buf, buf + 1, strlen(buf));
        if (!buf[0] && (val[0] || !required)) break;
        if (!buf[0] || !strcmp(buf, "-")) {
            if (required) {
                printf("  At least one recipient is needed in To.\n");
                continue;
            }
            if (val[0]) d->dirty = 1;
            val[0] = '\0';
            break;
        }
        if (!check_addresses(buf, &clean, why, sizeof why)) {
            printf("  %s Please try again.\n", why);
            continue;
        }
        if (strcmp(clean.data, val) != 0) {
            snprintf(val, n, "%s", clean.data);
            d->dirty = 1;
        }
        break;
    }
    sb_free(&clean);
    return 1;
}

static int ask_recipients(draft_t *d, int show_help) {
    if (show_help) {
        printf("  Separate several addresses with commas, e.g.  bob@%s, carol@%s\n", g_domain, g_domain);
        printf("  To = main recipients; Cc = copy, visible to all; Bcc = hidden copy, not visible to the others.\n");
        if (d->to[0] || d->cc[0] || d->bcc[0]) printf("  Press Enter to keep the value in [brackets], or type '-' to clear it.\n");
    }
    return ask_addresses(d, "To  (required)               ", d->to, sizeof d->to, 1) &&
           ask_addresses(d, "Cc  (optional, Enter = none) ", d->cc, sizeof d->cc, 0) &&
           ask_addresses(d, "Bcc (optional, Enter = none) ", d->bcc, sizeof d->bcc, 0);
}

static int ask_subject(draft_t *d) {
    char buf[202], prompt[200], cur[64];
    shown(d->subject, cur, sizeof cur);
    if (d->subject[0]) snprintf(prompt, sizeof prompt, "  Subject [%s] (Enter = keep, '-' = no subject): ", cur);
    else snprintf(prompt, sizeof prompt, "  Subject (Enter = no subject): ");
    if (!read_line(prompt, buf, sizeof buf)) return 0;
    if (!buf[0]) return 1;
    if (!strcmp(buf, "-")) buf[0] = '\0';
    if (strcmp(buf, d->subject) != 0) {
        snprintf(d->subject, sizeof d->subject, "%s", buf);
        d->dirty = 1;
    }
    return 1;
}

static int count_lines(const char *s) {
    int n = 0;
    if (!*s) return 0;
    for (; *s; s++)
        if (*s == '\n') n++;
    return n + (s[-1] != '\n');
}

static int type_text(draft_t *d, size_t pos) {
    printf("  Type your text. To finish, type a single '.' on a line by itself and press Enter.\n");
    if (read_body(&d->body, &pos) < 0) return 0;
    if (d->body.len != g_saved_body_len) d->dirty = 1;
    return 1;
}

/* Change the text of an existing message. 0 = compose closed. */
static int edit_text(draft_t *d) {
    int ch;
    printf("\n  Current text (%d line%s):\n" LINE "\n", count_lines(d->body.data), count_lines(d->body.data) == 1 ? "" : "s");
    print_text(d->body.data);
    if (d->body.len && d->body.data[d->body.len - 1] != '\n') printf("\n");
    printf(LINE "\n");
    printf("  1. Add text at the beginning\n  2. Add text at the end\n  3. Replace all of the text\n  4. Keep it as it is\n");
    ch = read_menu("  Choose 1-4 [4]: ", 1, 4, 1);
    if (ch == UI_CLOSED) return 0;
    if (ch == 1) return type_text(d, 0);
    if (ch == 2) {
        if (d->body.len && d->body.data[d->body.len - 1] != '\n') sb_puts(&d->body, "\n");
        return type_text(d, d->body.len);
    }
    if (ch == 3) {
        int ok = read_yes_no("  Delete all of the current text and type new text? (y/n) [n]: ", 0);
        if (ok == UI_CLOSED) return 0;
        if (ok) {
            sb_clear(&d->body);
            d->dirty = 1;
            return type_text(d, 0);
        }
    }
    return 1;
}

static size_t att_total(const draft_t *d) {
    size_t t = 0;
    int i;
    for (i = 0; i < d->natt; i++) t += d->att[i].len;
    return t;
}

static void list_attachments(const draft_t *d) {
    char sz[32], tot[32], lim[32];
    int i;
    if (!d->natt) {
        printf("  No files attached.\n");
        return;
    }
    fmt_size(att_total(d), tot, sizeof tot);
    fmt_size(MAX_ATT_TOTAL, lim, sizeof lim);
    printf("  Attached files (%d of at most %d, %s of %s):\n", d->natt, MAX_ATT, tot, lim);
    for (i = 0; i < d->natt; i++) {
        fmt_size(d->att[i].len, sz, sizeof sz);
        printf("    %d. %-30s %9s   %s\n", i + 1, d->att[i].name, sz, d->att[i].type);
    }
}

/* Clean up a typed path: spaces around it, surrounding quotes (from drag and
 * drop) and a leading ~ for the home folder. */
static void clean_path(const char *in, char *out, size_t n) {
    char tmp[1024];
    size_t l;
    const char *home = getenv("HOME");
    while (*in == ' ') in++;
    snprintf(tmp, sizeof tmp, "%s", in);
    l = strlen(tmp);
    while (l && tmp[l - 1] == ' ') tmp[--l] = '\0';
    if (l >= 2 && (tmp[0] == '\'' || tmp[0] == '"') && tmp[l - 1] == tmp[0]) {
        tmp[l - 1] = '\0';
        memmove(tmp, tmp + 1, l - 1);
    }
    if (tmp[0] == '~' && (tmp[1] == '/' || !tmp[1]) && home) snprintf(out, n, "%s%s", home, tmp + 1);
    else snprintf(out, n, "%s", tmp);
}

/* Ask for one file and attach it, explaining exactly what is wrong if it
 * cannot be attached. Returns 0 if the compose screen was closed. */
static int add_attachment(draft_t *d) {
    char buf[1024], path[1100], cwd[512], sz[32], lim[32];
    struct stat st;
    const char *base;
    size_t len;
    char *data;
    if (d->natt >= MAX_ATT) {
        printf("  You already have %d attachments, the most allowed per message.\n", MAX_ATT);
        return 1;
    }
    if (!getcwd(cwd, sizeof cwd)) snprintf(cwd, sizeof cwd, ".");
    printf("  Type the path of the file, e.g. /home/you/report.pdf or ~/notes.txt\n");
    printf("  (a relative path such as notes.txt is looked up in %s)\n", cwd);
    for (;;) {
        if (!read_line("  File to attach (Enter = cancel): ", buf, sizeof buf)) return 0;
        clean_path(buf, path, sizeof path);
        if (!path[0]) return 1;
        base = strrchr(path, '/');
        base = base ? base + 1 : path;
        if (stat(path, &st) != 0) {
            if (errno == ENOENT || errno == ENOTDIR) printf("  There is no file '%s'. Check the name and the folder.\n", path);
            else printf("  Cannot open '%s': %s.\n", path, strerror(errno));
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            printf("  '%s' is a folder. Please give the path of a file inside it.\n", path);
            continue;
        }
        if (!S_ISREG(st.st_mode)) {
            printf("  '%s' is not an ordinary file (it is a device or a pipe) and cannot be attached.\n", path);
            continue;
        }
        if (access(path, R_OK) != 0) {
            printf("  You do not have permission to read '%s'.\n", path);
            continue;
        }
        if (!*base || strlen(base) > 200) {
            printf("  The file name is too long (at most 200 characters).\n");
            continue;
        }
        if (blocked_type(base)) {
            printf("  '%s' is a program file (.exe, .bat, .js ...). These are blocked because they can spread viruses.\n", base);
            continue;
        }
        fmt_size(MAX_ATT_TOTAL, lim, sizeof lim);
        if ((size_t)st.st_size > MAX_ATT_TOTAL) {
            fmt_size((size_t)st.st_size, sz, sizeof sz);
            printf("  '%s' is %s. Attachments are limited to %s per message.\n", base, sz, lim);
            continue;
        }
        if (att_total(d) + (size_t)st.st_size > MAX_ATT_TOTAL) {
            fmt_size(MAX_ATT_TOTAL - att_total(d), sz, sizeof sz);
            printf("  '%s' does not fit: only %s of the %s allowed per message is left.\n", base, sz, lim);
            continue;
        }
        if (!(data = read_file(path, &len)) || len != (size_t)st.st_size) {
            printf("  Could not read all of '%s'.\n", path);
            free(data);
            continue;
        }
        snprintf(d->att[d->natt].name, sizeof d->att[d->natt].name, "%s", base);
        snprintf(d->att[d->natt].type, sizeof d->att[d->natt].type, "%s", guess_type(base));
        d->att[d->natt].data = (unsigned char *)data;
        d->att[d->natt].len = len;
        d->natt++;
        d->dirty = 1;
        fmt_size(len, sz, sizeof sz);
        printf("  Attached %s (%s, %s).\n", base, sz, guess_type(base));
        return 1;
    }
}

/* The attachment screen. Returns 0 if the compose screen was closed. */
static int edit_attachments(draft_t *d) {
    for (;;) {
        int ch, k;
        printf("\n  ----- Attachments -----\n");
        list_attachments(d);
        printf("  1. Add a file\n  2. Remove a file\n  3. Done with attachments\n");
        ch = read_menu("  Choose 1-3 [3]: ", 1, 3, 1);
        if (ch == UI_CLOSED) return 0;
        if (ch == UI_EMPTY || ch == 3) return 1;
        if (ch == 1) {
            if (!add_attachment(d)) return 0;
        } else if (!d->natt) {
            printf("  There are no attachments to remove.\n");
        } else {
            k = read_menu("  Number of the file to remove (Enter = cancel): ", 1, d->natt, 1);
            if (k == UI_CLOSED) return 0;
            if (k == UI_EMPTY) continue;
            printf("  Removed %s.\n", d->att[k - 1].name);
            free(d->att[k - 1].data);
            memmove(&d->att[k - 1], &d->att[k], (size_t)(d->natt - k) * sizeof d->att[0]);
            d->natt--;
            d->dirty = 1;
        }
    }
}

static void show_summary(const creds_t *c, const draft_t *d) {
    char first[64] = "", tot[32];
    const char *b = d->body.data;
    size_t k = 0;
    int i;
    while (*b == '\n') b++;
    while (b[k] && b[k] != '\n' && k < 40) k++;
    snprintf(first, sizeof first, "%.*s%s", (int)k, b, b[k] && b[k] != '\n' ? "..." : "");
    printf("\n" LINE "\n");
    printf(" From    : %s <%s>\n", c->name, c->addr);
    printf(" To      : %s\n", d->to[0] ? d->to : "(nobody yet - required)");
    printf(" Cc      : %s\n", d->cc[0] ? d->cc : "-");
    printf(" Bcc     : %s\n", d->bcc[0] ? d->bcc : "-");
    printf(" Subject : %s\n", d->subject[0] ? d->subject : "(no subject)");
    if (d->body.len) printf(" Text    : %d line(s), starting \"%s\"\n", count_lines(d->body.data), first);
    else printf(" Text    : (empty)\n");
    if (!d->natt) printf(" Attached: none\n");
    else {
        fmt_size(att_total(d), tot, sizeof tot);
        printf(" Attached: %d file(s), %s in total\n", d->natt, tot);
        for (i = 0; i < d->natt; i++) printf("             %d. %s\n", i + 1, d->att[i].name);
    }
    printf(LINE "\n");
}

/* ===================== the compose screen ===================== */

/* Ctrl-C or end of input: close the window and keep the work, as an email
 * program does when its compose window is closed. */
static void close_and_keep(const creds_t *c, draft_t *d, int mode) {
    int r;
    if (d->body.len != g_saved_body_len) d->dirty = 1;
    if (draft_empty(d)) {
        char err[600];
        if (d->uid[0] && mode != MODE_EDIT) mb_discard_draft(c, d, err, sizeof err);
        printf("\nCompose closed. The message was empty, so nothing was kept.\n");
        return;
    }
    if (!d->dirty && (d->uid[0] || d->local_id[0])) {
        printf("\nCompose closed. The message is in %s.\n", d->uid[0] ? "Drafts" : "'Saved on this computer'");
        return;
    }
    r = save_draft_any(c, d, 1, 0);
    if (r == 0) printf("\nCompose closed. Your message is saved in Drafts.\n");
    else if (r == 1) printf("\nCompose closed. Your message is kept on this computer.\n");
}

/* Cancel editing: put the draft back exactly as it was before. */
static int cancel_edit(const creds_t *c, draft_t *d) {
    char err[600], fe[600], dir[700], path[1000];
    if (d->body.len != g_saved_body_len) d->dirty = 1;
    if (!d->dirty && !strcmp(d->uid, d->orig_uid)) {
        printf("No changes were made. The draft is as it was.\n");
        return 1;
    }
    switch (read_yes_no("Throw away your changes and keep the draft as it was? (y/n) [n]: ", 0)) {
    case UI_CLOSED: return -1;
    case 0: return 0;
    }
    if (d->local_origin) { /* the original lives on this computer */
        local_dir(c->user, dir, sizeof dir);
        snprintf(path, sizeof path, "%s/%s.eml", dir, d->local_id);
        if (d->local_id[0] && d->orig) write_file_atomic(path, d->orig, d->orig_len);
        if (d->uid[0]) mb_discard_draft(c, d, err, sizeof err);
        printf("Your changes were thrown away. The message is as it was.\n");
        return 1;
    }
    if (mb_restore_original_draft(c, d, err, sizeof err) != 0) {
        printf("Could not put the original back: %s\n", friendly(err, fe, sizeof fe));
        return 0;
    }
    if (d->local_id[0]) mb_delete_local(c, d->local_id, err, sizeof err);
    printf("Your changes were thrown away. The draft is as it was.\n");
    return 1;
}

static void compose_run(const creds_t *c, draft_t *d, const char *title, int mode) {
    char err[600], fe[600];
    int nrcpt, saved;
    const char *last = mode == MODE_EDIT ? "Cancel editing (keep the draft as it was)" : "Discard this message";

    g_ac = c;
    g_ad = d;
    g_saved_body_len = d->body.len;
    ui_compose_mode(autosave, g_autosave_secs);

    printf("\n================ %s ================\n", title);
    if (mode == MODE_EDIT) {
        printf("You are editing a saved message. Choose below what to change: recipients (3),\n"
               "subject (4), text (5) or attachments (6). Then Send (1) or Save (2) the changes,\n"
               "or Cancel (8) to leave the draft exactly as it was.\n");
    } else {
        printf("Steps: 1) recipients  2) subject  3) message text  4) attachments.\n"
               "Then you can review everything and Send, Save as draft, change any part, or Discard.\n");
    }
    printf("Your work is saved to Drafts automatically every %d s. Ctrl-C closes this screen and keeps it.\n",
           g_autosave_secs);

    if (mode == MODE_NEW || mode == MODE_FORWARD) {
        printf("\nStep 1 of 4 - Recipients\n");
        if (!ask_recipients(d, 1)) goto closed;
        printf("\nStep 2 of 4 - Subject\n");
        if (!ask_subject(d)) goto closed;
    } else if (mode == MODE_REPLY) {
        printf("\nStep 1 of 4 - Recipients:  To %s%s%s\n", d->to, d->cc[0] ? "   Cc " : "", d->cc);
        printf("Step 2 of 4 - Subject:     %s\n", d->subject);
        printf("(You can change both from the review screen.)\n");
    }
    if (mode != MODE_EDIT) {
        printf("\nStep 3 of 4 - Message text\n");
        if (mode != MODE_NEW) printf("  Your text goes above the original message, which is quoted below it.\n");
        if (!type_text(d, 0)) goto closed;
        printf("\nStep 4 of 4 - Attachments\n");
        if (d->natt) list_attachments(d);
        switch (read_yes_no(d->natt ? "  Add or remove attachments? (y/n) [n]: " : "  Attach files? (y/n) [n]: ", 0)) {
        case UI_CLOSED: goto closed;
        case 1:
            if (!edit_attachments(d)) goto closed;
        }
    }

    for (;;) {
        int ch;
        show_summary(c, d);
        printf(" 1. Send\n 2. Save as draft and close\n 3. Change recipients (To, Cc, Bcc)\n 4. Change subject\n"
               " 5. Change message text\n 6. Add or remove attachments\n 7. Show the whole message text\n 8. %s\n", last);
        ch = read_menu("Choose 1-8: ", 1, 8, 0);
        if (ch == UI_CLOSED) goto closed;
        if (ch == 1) {
            printf("Sending...\n");
            if (mb_send(c, d, &nrcpt, &saved, err, sizeof err) == 0) {
                printf("Message sent to %d recipient%s.\n", nrcpt, nrcpt == 1 ? "" : "s");
                if (!saved) printf("Note: the message was sent, but a copy could not be put in Sent.\n");
                if (d->local_id[0]) mb_delete_local(c, d->local_id, err, sizeof err);
                break;
            }
            printf("\n*** Not sent: %s\n", friendly(err, fe, sizeof fe));
            printf("Nothing was lost. Fix the problem (options 3-6) and choose Send again, or save it (2).\n");
        } else if (ch == 2) {
            d->dirty = 1;
            ch = save_draft_any(c, d, 1, 0);
            if (ch == 0) printf("Saved in Drafts.\n");
            if (ch >= 0) break;
        } else if (ch == 3) {
            if (!ask_recipients(d, 1)) goto closed;
        } else if (ch == 4) {
            if (!ask_subject(d)) goto closed;
        } else if (ch == 5) {
            if (!edit_text(d)) goto closed;
        } else if (ch == 6) {
            if (!edit_attachments(d)) goto closed;
        } else if (ch == 7) {
            printf("\n" LINE "\n");
            print_text(d->body.data);
            if (d->body.len && d->body.data[d->body.len - 1] != '\n') printf("\n");
            printf(LINE "\n");
        } else if (mode == MODE_EDIT) {
            int r = cancel_edit(c, d);
            if (r < 0) goto closed;
            if (r) break;
        } else {
            int r = read_yes_no("Discard this message? It will be deleted and cannot be recovered. (y/n) [n]: ", 0);
            if (r == UI_CLOSED) goto closed;
            if (!r) continue;
            if (mb_discard_draft(c, d, err, sizeof err) != 0) {
                printf("Could not remove the saved draft: %s\n", friendly(err, fe, sizeof fe));
                continue;
            }
            if (d->local_id[0]) mb_delete_local(c, d->local_id, err, sizeof err);
            printf("Message discarded.\n");
            break;
        }
    }
    goto out;

closed:
    ui_compose_mode(NULL, 0); /* leave compose mode before saving, so prompts behave normally */
    close_and_keep(c, d, mode);
out:
    ui_compose_mode(NULL, 0);
    g_ad = NULL;
    g_ac = NULL;
}

/* ===================== entry points ===================== */

void compose_new(const creds_t *c) {
    draft_t d;
    draft_init(&d);
    compose_run(c, &d, "New email", MODE_NEW);
    draft_free(&d);
}

/* Reopen a draft (from Drafts) or a message kept on this computer. */
void compose_edit(const creds_t *c, const char *raw, size_t len, const char *uid, const char *local_id) {
    draft_t d;
    draft_init(&d);
    draft_from_message(&d, raw, len);
    if (uid) snprintf(d.uid, sizeof d.uid, "%s", uid);
    if (local_id) {
        snprintf(d.local_id, sizeof d.local_id, "%s", local_id);
        d.local_origin = 1;
    }
    snprintf(d.orig_uid, sizeof d.orig_uid, "%s", d.uid);
    d.orig = malloc(len + 1);
    if (d.orig) {
        memcpy(d.orig, raw, len);
        d.orig_len = len;
    }
    compose_run(c, &d, "Edit draft", MODE_EDIT);
    draft_free(&d);
}

/* Split an address list on commas outside quotes, adding each address not yet
 * in `seen` and not my own. */
static void add_recipients(const creds_t *c, const char *list, sbuf *out, sbuf *seen) {
    char tok[600], a[256], key[260];
    const char *p = list;
    while (*p) {
        size_t o = 0;
        int q = 0;
        for (; *p && (q || *p != ','); p++) {
            if (*p == '"') q = !q;
            if (o + 1 < sizeof tok) tok[o++] = *p;
        }
        tok[o] = '\0';
        if (*p == ',') p++;
        addr_of(tok, a, sizeof a);
        if (!a[0] || !strchr(a, '@') || is_me(c, a)) continue;
        snprintf(key, sizeof key, ",%s,", a);
        if (seen->data && strstr(seen->data, key)) continue;
        sb_puts(seen, key);
        if (out->len) sb_puts(out, ", ");
        sb_puts(out, a);
    }
}

/* References = the original's References + its Message-ID. If that grows too
 * long, keep the first ID (start of the conversation) and the newest ones. */
static void build_refs(const char *refs, const char *msgid, char *out, size_t n) {
    const char *ids[64];
    size_t lens[64], used;
    int k = 0, i, start;
    const char *p;
    sbuf all;
    sb_init(&all);
    sb_puts(&all, refs);
    sb_puts(&all, " ");
    sb_puts(&all, msgid);
    for (p = all.data; k < 64 && (p = strchr(p, '<')) != NULL;) {
        const char *e = strchr(p, '>');
        if (!e) break;
        ids[k] = p;
        lens[k++] = (size_t)(e - p + 1);
        p = e + 1;
    }
    out[0] = '\0';
    if (!k) {
        sb_free(&all);
        return;
    }
    used = lens[0] + 1;
    for (start = k; start > 1 && used + lens[start - 1] + 1 < n - 1 && used + lens[start - 1] < 900; start--)
        used += lens[start - 1] + 1;
    snprintf(out, n, "%.*s", (int)lens[0], ids[0]);
    for (i = start; i < k; i++) {
        size_t l = strlen(out);
        snprintf(out + l, n - l, " %.*s", (int)lens[i], ids[i]);
    }
    sb_free(&all);
}

/* Reply ('r'), Reply all ('a') or Forward ('f') to an opened message. */
void compose_respond(const creds_t *c, opened_t *o, int how) {
    draft_t d;
    sbuf to, cc, seen;
    const char *s = o->subj;
    int i;

    draft_init(&d);
    sb_init(&to);
    sb_init(&cc);
    sb_init(&seen);
    while (!strncasecmp(s, "Re:", 3) || !strncasecmp(s, "Fw:", 3) || !strncasecmp(s, "Fwd:", 4)) {
        s += s[2] == ':' ? 3 : 4;
        while (*s == ' ') s++;
    }
    snprintf(d.subject, sizeof d.subject, "%s %.480s", how == 'f' ? "Fw:" : "Re:", s);

    if (how == 'f') {
        for (i = 0; i < o->mm.natt && d.natt < MAX_ATT; i++) { /* forward keeps the attachments */
            mime_att *a = &d.att[d.natt];
            *a = o->mm.att[i];
            a->data = malloc(a->len ? a->len : 1);
            if (!a->data) break;
            memcpy(a->data, o->mm.att[i].data, a->len);
            d.natt++;
        }
    } else {
        if (is_me(c, o->from)) { /* replying to my own message: write to its recipients again */
            add_recipients(c, o->to, &to, &seen);
            if (how == 'a') add_recipients(c, o->cc, &cc, &seen);
        } else {
            add_recipients(c, o->replyto[0] ? o->replyto : o->from, &to, &seen);
            if (how == 'a') {
                add_recipients(c, o->to, &to, &seen);
                add_recipients(c, o->cc, &cc, &seen);
            }
        }
        if (!to.len && !cc.len) snprintf(d.to, sizeof d.to, "%s", c->addr);
        else snprintf(d.to, sizeof d.to, "%s", to.len ? to.data : "");
        snprintf(d.cc, sizeof d.cc, "%s", cc.len ? cc.data : "");
        /* threading headers: this reply belongs to the original's conversation */
        snprintf(d.in_reply_to, sizeof d.in_reply_to, "%s", o->msgid);
        build_refs(o->refs, o->msgid, d.references, sizeof d.references);
        if (strcmp(o->s->folder, FOLDER_LOCAL) != 0) {
            snprintf(d.reply_folder, sizeof d.reply_folder, "%s", o->s->folder);
            snprintf(d.reply_uid, sizeof d.reply_uid, "%.60s", o->s->id);
        }
    }

    /* the original goes below the new text, Outlook style */
    sb_printf(&d.body, "\n\n-----Original Message-----\nFrom: %s\nSent: %s\nTo: %s\n", o->from, o->date, o->to);
    if (o->cc[0]) sb_printf(&d.body, "Cc: %s\n", o->cc);
    sb_printf(&d.body, "Subject: %s\n\n", o->subj);
    for (s = o->mm.text; *s; s++)
        if (*s != '\r') sb_append(&d.body, s, 1);
    d.dirty = 1;

    compose_run(c, &d, how == 'f' ? "Forward" : how == 'a' ? "Reply all" : "Reply", how == 'f' ? MODE_FORWARD : MODE_REPLY);
    draft_free(&d);
    sb_free(&to);
    sb_free(&cc);
    sb_free(&seen);
}
