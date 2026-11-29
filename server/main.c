/*
 * Inlook mail server: SMTP + POP3 + IMAP over TCP.
 * One forked child process per connection.
 */
#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <errno.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/select.h>
#include <sys/socket.h>

char g_domain[128] = "inlook.test";
char g_datadir[512] = "./maildata";

static void usage(const char *p) {
    fprintf(stderr,
            "Usage:\n"
            "  %s [--domain D] [--data DIR] [--smtp-port N] [--pop3-port N] [--imap-port N]\n"
            "  %s adduser <username> <password> [--data DIR]\n\n"
            "Defaults: domain inlook.test, data ./maildata, SMTP 2525, POP3 1110, IMAP 1143\n",
            p, p);
}

int main(int argc, char **argv) {
    int ports[3] = {2525, 1110, 1143};
    int ls[3], i, k;
    const char *au = NULL, *ap = NULL;

    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--domain") && i + 1 < argc) snprintf(g_domain, sizeof g_domain, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--data") && i + 1 < argc) snprintf(g_datadir, sizeof g_datadir, "%s", argv[++i]);
        else if (!strcmp(argv[i], "--smtp-port") && i + 1 < argc) ports[0] = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--pop3-port") && i + 1 < argc) ports[1] = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--imap-port") && i + 1 < argc) ports[2] = atoi(argv[++i]);
        else if (!strcmp(argv[i], "adduser") && i + 2 < argc) {
            au = argv[++i];
            ap = argv[++i];
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    str_lower(g_domain);
    if (store_init() != 0) {
        fprintf(stderr, "Cannot create data directory %s\n", g_datadir);
        return 1;
    }

    if (au) {
        char u[64];
        int r;
        snprintf(u, sizeof u, "%s", au);
        str_lower(u);
        r = user_add(u, ap);
        if (r == 0) printf("Created %s@%s\n", u, g_domain);
        else if (r == 1) printf("User %s already exists\n", u);
        else if (r == 2) printf("Invalid username or password (username: 1-31 chars of a-z 0-9 . _ -)\n");
        else printf("Could not write to %s\n", g_datadir);
        return r == 0 ? 0 : 1;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN); /* children are reaped automatically */

    for (k = 0; k < 3; k++) {
        ls[k] = tcp_listen(ports[k]);
        if (ls[k] < 0) return 1;
    }
    log_line("Inlook mail server for @%s, data in %s", g_domain, g_datadir);
    log_line("Listening on SMTP %d, POP3 %d, IMAP %d", ports[0], ports[1], ports[2]);

    for (;;) {
        fd_set rf;
        int mx = 0;
        FD_ZERO(&rf);
        for (k = 0; k < 3; k++) {
            FD_SET(ls[k], &rf);
            if (ls[k] > mx) mx = ls[k];
        }
        if (select(mx + 1, &rf, NULL, NULL, NULL) < 0) {
            if (errno == EINTR) continue;
            perror("select");
            return 1;
        }
        for (k = 0; k < 3; k++) {
            int fd;
            pid_t pid;
            if (!FD_ISSET(ls[k], &rf)) continue;
            fd = accept(ls[k], NULL, NULL);
            if (fd < 0) continue;
            pid = fork();
            if (pid == 0) {
                char peer[64];
                int j;
                for (j = 0; j < 3; j++) close(ls[j]);
                set_timeouts(fd, 300);
                peer_addr(fd, peer, sizeof peer);
                if (k == 0) handle_smtp(fd, peer);
                else if (k == 1) handle_pop3(fd, peer);
                else handle_imap(fd, peer);
                close(fd);
                _exit(0);
            }
            if (pid < 0) perror("fork");
            close(fd);
        }
    }
}
