/*
 * Inlook mail client: serves the web UI over HTTP and talks to the mail
 * server with SMTP / IMAP / POP3. One thread per browser request.
 */
#include "client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <signal.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>

char g_server[256] = "127.0.0.1";
int g_smtp_port = 2525, g_pop3_port = 1110, g_imap_port = 1143;
char g_domain[128] = "inlook.test";
char g_localdir[512] = "./localmail";
char g_webdir[512] = "./web";

static void usage(const char *p) {
    fprintf(stderr,
            "Usage: %s --server HOST [options]\n"
            "  --server HOST       mail server host/IP          (default 127.0.0.1)\n"
            "  --smtp-port N       (default 2525)\n"
            "  --pop3-port N       (default 1110)\n"
            "  --imap-port N       (default 1143)\n"
            "  --domain D          mail domain                  (default inlook.test)\n"
            "  --http-port N       web UI port                  (default 8080)\n"
            "  --local DIR         POP3 local copies            (default ./localmail)\n"
            "  --web DIR           web UI files                 (default ./web)\n",
            p);
}

static void *worker(void *arg) {
    int fd = (int)(intptr_t)arg;
    http_req r;
    int rc = http_read(fd, &r);
    if (rc == 0) api_handle(fd, &r);
    else if (rc == -2) http_error(fd, 413, "Request too large");
    sb_free(&r.raw);
    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    int http_port = 8080, i, lfd;
    pthread_attr_t attr;

    for (i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            usage(argv[0]);
            return 0;
        }
        if (!v) {
            usage(argv[0]);
            return 1;
        }
        if (!strcmp(a, "--server")) snprintf(g_server, sizeof g_server, "%s", v);
        else if (!strcmp(a, "--smtp-port")) g_smtp_port = atoi(v);
        else if (!strcmp(a, "--pop3-port")) g_pop3_port = atoi(v);
        else if (!strcmp(a, "--imap-port")) g_imap_port = atoi(v);
        else if (!strcmp(a, "--domain")) snprintf(g_domain, sizeof g_domain, "%s", v);
        else if (!strcmp(a, "--http-port")) http_port = atoi(v);
        else if (!strcmp(a, "--local")) snprintf(g_localdir, sizeof g_localdir, "%s", v);
        else if (!strcmp(a, "--web")) snprintf(g_webdir, sizeof g_webdir, "%s", v);
        else {
            usage(argv[0]);
            return 1;
        }
        i++;
    }
    str_lower(g_domain);
    signal(SIGPIPE, SIG_IGN);
    if (mkdir_p(g_localdir) != 0) {
        fprintf(stderr, "Cannot create %s\n", g_localdir);
        return 1;
    }
    lfd = tcp_listen(http_port);
    if (lfd < 0) return 1;

    log_line("Inlook mail client: web UI on http://0.0.0.0:%d/", http_port);
    log_line("Mail server %s (SMTP %d, IMAP %d, POP3 %d), domain @%s", g_server, g_smtp_port, g_imap_port,
             g_pop3_port, g_domain);
    log_line("Local (POP3) copies in %s", g_localdir);

    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    for (;;) {
        pthread_t th;
        int fd = accept(lfd, NULL, NULL);
        if (fd < 0) continue;
        set_timeouts(fd, 30);
        if (pthread_create(&th, &attr, worker, (void *)(intptr_t)fd) != 0) close(fd);
    }
}
