/*
 * Conversations (threads).
 *
 * Every message carries a unique Message-ID. A reply adds two headers:
 *   In-Reply-To: <id of the message being answered>
 *   References:  <id of the first message> ... <id of the message being answered>
 *
 * Two messages belong to the same conversation when they share any of these
 * IDs (directly or through other messages). So a reply-to-a-reply still joins
 * the thread even if the middle message was deleted, and two unrelated emails
 * to the same person stay separate - same sender, recipient or subject alone
 * never groups messages.
 *
 * Implementation: union-find over the messages. All IDs are collected and
 * sorted; messages that mention the same ID are united.
 */
#include "client.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct { const char *id; size_t len; int msg; } idref;

static int *parent;

static int find(int x) {
    while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
    }
    return x;
}

static void unite(int a, int b) {
    a = find(a);
    b = find(b);
    if (a < b) parent[b] = a;
    else if (b < a) parent[a] = b;
}

static int cmp_ref(const void *x, const void *y) {
    const idref *a = x, *b = y;
    size_t n = a->len < b->len ? a->len : b->len;
    int c = strncasecmp(a->id, b->id, n);
    if (c) return c;
    return a->len < b->len ? -1 : a->len > b->len;
}

/* Add every "<...>" token in s to refs. */
static void collect(const char *s, int msg, idref **refs, int *nr, int *cap) {
    const char *p = s;
    while ((p = strchr(p, '<')) != NULL) {
        const char *e = strchr(p, '>');
        if (!e) break;
        if (e - p > 2) {
            if (*nr == *cap) {
                idref *na;
                *cap = *cap ? *cap * 2 : 64;
                na = realloc(*refs, (size_t)*cap * sizeof **refs);
                if (!na) return;
                *refs = na;
            }
            (*refs)[*nr].id = p;
            (*refs)[*nr].len = (size_t)(e - p + 1);
            (*refs)[*nr].msg = msg;
            (*nr)++;
        }
        p = e + 1;
    }
}

void thread_assign(summary_t *a, int n) {
    idref *refs = NULL;
    int nr = 0, cap = 0, i;
    if (n <= 0) return;
    parent = malloc((size_t)n * sizeof *parent);
    if (!parent) {
        for (i = 0; i < n; i++) a[i].thread = i;
        return;
    }
    for (i = 0; i < n; i++) {
        parent[i] = i;
        collect(a[i].msgid, i, &refs, &nr, &cap);
        collect(a[i].in_reply_to, i, &refs, &nr, &cap);
        collect(a[i].references, i, &refs, &nr, &cap);
    }
    if (nr) qsort(refs, (size_t)nr, sizeof *refs, cmp_ref);
    for (i = 1; i < nr; i++)
        if (!cmp_ref(&refs[i - 1], &refs[i])) unite(refs[i - 1].msg, refs[i].msg);
    for (i = 0; i < n; i++) a[i].thread = find(i);
    free(refs);
    free(parent);
    parent = NULL;
}
