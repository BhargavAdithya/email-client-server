/*
 * Inlook mail server: SMTP + POP3 + IMAP over TCP.
 *
 * How it runs
 *   1. Open three listening sockets (one port per protocol).
 *   2. Wait with select() until one of them has a new connection.
 *   3. accept() it and fork() a child process that talks to that one client.
 *      The parent goes straight back to waiting, so many clients are served
 *      at the same time and a crash in one conversation cannot affect others.
 *
 * Stopping it (graceful shutdown)
 *   From another terminal:   ./bin/mailserver stop
 *   That reads the server's process id from <data>/mailserver.pid and sends it
 *   the signal SIGTERM - the standard Unix "please stop" request (systemctl and
 *   kill use the same). Ctrl-C in the server's terminal sends SIGINT, which is
 *   handled the same way. The server then:
 *     - closes its listening sockets, so no new connections are accepted;
 *     - tells every connected client to finish: each child completes the
 *       command it is working on, says goodbye in its protocol (SMTP 421,
 *       IMAP "* BYE", POP3 "-ERR") and closes the socket;
 *     - waits up to 10 seconds for them, then removes the PID file and exits.
 */
#include "server.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/select.h>
#include <sys/socket.h>

char g_domain[128] = "inlook.test";
char g_datadir[512] = "./maildata";
int g_idle_timeout = 300;

#define MAX_CLIENTS 100   /* simultaneous connections; more are refused politely */
#define STOP_WAIT 10      /* seconds to wait for connected clients at shutdown */

static pid_t g_children[MAX_CLIENTS];
static int g_nchildren = 0;
static volatile sig_atomic_t g_ctrlc = 0;   /* Ctrl-C was pressed (ignored) */

static void on_stop_signal(int sig) {
    g_stop_requested = 1;
}

/* Ctrl-C only sets a flag; the main loop prints a reminder and keeps running. */
static void on_ctrl_c(int sig) {
    (void)sig;
    g_ctrlc = 1;
}

static void usage(const char *p) {
    fprintf(stderr,
            "Usage:\n"
            "  %s [--domain D] [--data DIR] [--smtp-port N] [--pop3-port N] [--imap-port N]\n"
            "      [--idle-timeout SECONDS] [--trace]\n"
            "      start the server (stop it with: %s stop)\n"
            "  %s stop [--data DIR]\n"
            "      gracefully stop the server that uses DIR (run this from another terminal)\n"
            "  %s adduser <address> <password> [\"Full Name\"] [--data DIR]\n"
            "      create an account, e.g. adduser alice@inlook.test secret1 \"Alice Smith\"\n\n"
            "Defaults: domain inlook.test, data ./maildata, SMTP 2525, POP3 1110, IMAP 1143.\n"
            "--trace also prints every protocol line (C: client, S: server).\n",
            p, p, p, p);
}

static void pid_path(char *out, size_t n) { snprintf(out, n, "%s/mailserver.pid", g_datadir); }

static pid_t read_pid(void) {
    char p[700], *s;
    pid_t pid = 0;
    pid_path(p, sizeof p);
    if ((s = read_file(p, NULL)) != NULL) {
        pid = (pid_t)atol(s);
        free(s);
    }
    return pid > 1 && kill(pid, 0) == 0 ? pid : 0; /* kill(pid, 0) only checks the process exists */
}

/* "mailserver stop": ask the running server to shut down and wait for it. */
static int stop_server(void) {
    pid_t pid = read_pid();
    int i;
    if (!pid) {
        printf("No mail server is running with data directory %s.\n", g_datadir);
        return 1;
    }
    printf("Asking the mail server (process %ld) to shut down...\n", (long)pid);
    if (kill(pid, SIGTERM) != 0) {
        printf("Could not send the request: %s\n", strerror(errno));
        return 1;
    }
    for (i = 0; i < (STOP_WAIT + 5) * 10; i++) {
        usleep(100000);
        /* done when the process is gone, or when it has removed its pid file
         * (its very last step - the process may linger a moment as a zombie) */
        if (kill(pid, 0) != 0 || read_pid() == 0) {
            printf("The mail server has shut down.\n");
            return 0;
        }
    }
    printf("The mail server is still running after %d seconds. Check its terminal or log.\n", STOP_WAIT + 5);
    return 1;
}

/* Print the addresses that clients on other machines can use. */
static void log_addresses(const int *ports) {
    struct ifaddrs *ifs, *i;
    int any = 0;
    log_line("Listening on 0.0.0.0 (all network interfaces): SMTP port %d, POP3 port %d, IMAP port %d", ports[0],
             ports[1], ports[2]);
    if (getifaddrs(&ifs) != 0) return;
    for (i = ifs; i; i = i->ifa_next) {
        char ip[64];
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, ip, sizeof ip);
        if (!strncmp(ip, "127.", 4)) continue;
        log_line("  Clients on other machines connect with:  ./bin/mailclient --server %s   (%s)", ip, i->ifa_name);
        any = 1;
    }
    freeifaddrs(ifs);
    log_line("  Clients on this machine connect with:    ./bin/mailclient --server 127.0.0.1");
    if (!any) log_line("  (No network interface besides loopback was found.)");
}

static void reap_children(int report) {
    pid_t pid;
    int st, k;
    while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
        for (k = 0; k < g_nchildren; k++)
            if (g_children[k] == pid) {
                g_children[k] = g_children[--g_nchildren];
                break;
            }
        if (WIFSIGNALED(st) && report) log_error("Connection process %ld ended abnormally (signal %d)", (long)pid, WTERMSIG(st));
    }
}

static void refuse_busy(int fd, int proto) {
    static const char *msg[3] = {"421 4.3.2 Too many connections, try again later\r\n",
                                 "-ERR Too many connections, try again later\r\n",
                                 "* BYE Too many connections, try again later\r\n"};
    if (send(fd, msg[proto], strlen(msg[proto]), MSG_NOSIGNAL) < 0) { /* nothing more to do */ }
}

int main(int argc, char **argv) {
    static const char *names[3] = {"SMTP", "POP3", "IMAP"};
    int ports[3] = {2525, 1110, 1143};
    int ls[3], i, k, stop_cmd = 0;
    const char *au = NULL, *ap = NULL, *an = NULL;
    struct sigaction sa;
    char pidp[700], pidtxt[32];
    time_t deadline;

    for (i = 1; i < argc; i++) {
        long v;
        int port_opt = !strcmp(argv[i], "--smtp-port") || !strcmp(argv[i], "--pop3-port") || !strcmp(argv[i], "--imap-port");
        if (!strcmp(argv[i], "--domain") && i + 1 < argc) {
            snprintf(g_domain, sizeof g_domain, "%s", argv[++i]);
        } else if (!strcmp(argv[i], "--data") && i + 1 < argc) {
            snprintf(g_datadir, sizeof g_datadir, "%s", argv[++i]);
        } else if (port_opt && i + 1 < argc) {
            if (!parse_int(argv[i + 1], 1, 65535, &v)) {
                fprintf(stderr, "%s needs a port number between 1 and 65535, not '%s'\n", argv[i], argv[i + 1]);
                return 1;
            }
            ports[argv[i][2] == 's' ? 0 : argv[i][2] == 'p' ? 1 : 2] = (int)v;
            i++;
        } else if (!strcmp(argv[i], "--idle-timeout") && i + 1 < argc) {
            if (!parse_int(argv[i + 1], 1, 86400, &v)) {
                fprintf(stderr, "--idle-timeout needs a number of seconds between 1 and 86400\n");
                return 1;
            }
            g_idle_timeout = (int)v;
            i++;
        } else if (!strcmp(argv[i], "--trace")) {
            g_trace = 1;
        } else if (!strcmp(argv[i], "stop")) {
            stop_cmd = 1;
        } else if (!strcmp(argv[i], "adduser") && i + 2 < argc) {
            au = argv[++i];
            ap = argv[++i];
            if (i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0) an = argv[++i];
        } else if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 1;
        }
    }
    str_lower(g_domain);
    if (ports[0] == ports[1] || ports[0] == ports[2] || ports[1] == ports[2]) {
        fprintf(stderr, "The three ports must be different.\n");
        return 1;
    }
    if (stop_cmd) return stop_server();
    if (store_init() != 0) {
        fprintf(stderr, "Cannot create data directory %s\n", g_datadir);
        return 1;
    }

    if (au) {
        char u[64];
        const char *why = "";
        int r;
        if (!account_user(au, u, sizeof u)) {
            printf("Invalid address '%s'. Use name@%s (name: 1-31 of a-z 0-9 . _ -).\n", au, g_domain);
            return 1;
        }
        if (!an) an = u;
        if (!valid_password(ap, &why) || !valid_display_name(an, &why)) {
            printf("%s\n", why);
            return 1;
        }
        r = account_add(u, ap, an);
        if (r == 0) printf("Created %s@%s (%s)\n", u, g_domain, an);
        else if (r == 1) printf("The address %s@%s is already registered.\n", u, g_domain);
        else printf("Could not write to %s\n", g_datadir);
        return r == 0 ? 0 : 1;
    }

    if (read_pid()) {
        fprintf(stderr, "A mail server is already running for %s (process %ld). Stop it first: %s stop\n", g_datadir,
                (long)read_pid(), argv[0]);
        return 1;
    }

    /* SIGTERM ("mailserver stop") and SIGINT (Ctrl-C) only set a flag; the
     * loop below notices it. No SA_RESTART, so select() wakes up at once. */
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGTERM, &sa, NULL);       /* "mailserver stop" -> graceful shutdown */
    sa.sa_handler = on_ctrl_c;
    sigaction(SIGINT, &sa, NULL);        /* Ctrl-C -> ignored, server keeps running */
    signal(SIGPIPE, SIG_IGN); /* writing to a vanished client must not kill us */

    log_line("Inlook mail server starting (domain @%s, data in %s, process %ld)", g_domain, g_datadir, (long)getpid());
    for (k = 0; k < 3; k++) {
        ls[k] = tcp_listen(ports[k]);
        if (ls[k] < 0) {
            while (k--) close(ls[k]);
            log_error("Server not started.");
            return 1;
        }
    }
    pid_path(pidp, sizeof pidp);
    snprintf(pidtxt, sizeof pidtxt, "%ld\n", (long)getpid());
    write_file_atomic(pidp, pidtxt, strlen(pidtxt));
    log_line("Server started successfully.");
    log_addresses(ports);
    log_line("To stop the server, run in another terminal:  %s stop%s%s", argv[0],
             strcmp(g_datadir, "./maildata") ? " --data " : "", strcmp(g_datadir, "./maildata") ? g_datadir : "");

    while (!g_stop_requested) {
        fd_set rf;
        struct timeval tv = {1, 0};
        int mx = 0, r;
        reap_children(1);
        if (g_ctrlc) {
            g_ctrlc = 0;
            log_line("Ctrl-C ignored: the server keeps running. To stop it, run in another terminal:  %s stop", argv[0]);
        }
        FD_ZERO(&rf);
        for (k = 0; k < 3; k++) {
            FD_SET(ls[k], &rf);
            if (ls[k] > mx) mx = ls[k];
        }
        r = select(mx + 1, &rf, NULL, NULL, &tv);
        if (r < 0) {
            if (errno == EINTR) continue; /* a signal arrived: the loop condition decides */
            log_error("select() failed: %s", strerror(errno));
            break;
        }
        for (k = 0; k < 3 && r > 0; k++) {
            char peer[80];
            int fd;
            pid_t pid;
            if (!FD_ISSET(ls[k], &rf)) continue;
            fd = accept(ls[k], NULL, NULL);
            if (fd < 0) continue;
            peer_addr(fd, peer, sizeof peer);
            reap_children(1);
            if (g_nchildren >= MAX_CLIENTS) {
                log_error("[%s %s] Refused: already %d connections", names[k], peer, MAX_CLIENTS);
                refuse_busy(fd, k);
                close(fd);
                continue;
            }
            pid = fork();
            if (pid == 0) { /* child: serve this one client, then exit */
                int j;
                for (j = 0; j < 3; j++) close(ls[j]);
                signal(SIGINT, SIG_IGN); /* Ctrl-C in the server terminal must not end client sessions */
                set_timeouts(fd, 60); /* a stalled client cannot block a send/recv for more than 60 s */
                if (k == 0) handle_smtp(fd, peer);
                else if (k == 1) handle_pop3(fd, peer);
                else handle_imap(fd, peer);
                close(fd);
                _exit(0);
            }
            if (pid < 0) {
                log_error("[%s %s] fork() failed: %s - connection closed", names[k], peer, strerror(errno));
                refuse_busy(fd, k);
            } else {
                g_children[g_nchildren++] = pid;
            }
            close(fd); /* the child has its own copy of the socket */
        }
    }

    /* ---------- graceful shutdown ---------- */
    log_line("Shutdown initiated (stop request received).");
    for (k = 0; k < 3; k++) close(ls[k]);
    log_line("Listening sockets closed: no new connections are accepted.");
    reap_children(0);
    if (g_nchildren) {
        log_line("Asking %d connected client session(s) to finish their current command and disconnect...", g_nchildren);
        for (i = 0; i < g_nchildren; i++) kill(g_children[i], SIGTERM);
    }
    deadline = time(NULL) + STOP_WAIT;
    while (g_nchildren && time(NULL) < deadline) {
        usleep(100000);
        reap_children(1);
    }
    if (g_nchildren) {
        log_error("%d session(s) did not finish within %d seconds; ending them.", g_nchildren, STOP_WAIT);
        for (i = 0; i < g_nchildren; i++) kill(g_children[i], SIGKILL);
        while (g_nchildren && waitpid(-1, NULL, 0) > 0) g_nchildren--;
    } else {
        log_line("All client sessions closed.");
    }
    unlink(pidp);
    log_line("Shutdown completed. Goodbye.");
    return 0;
}

/* One log line describing how a connection ended. `clean` = the client said
 * goodbye (QUIT / LOGOUT); otherwise `err` (CONN_*) says what happened. */
void log_disconnect(const char *tag, int clean, int err, const char *extra) {
    const char *x = extra && *extra ? extra : "";
    if (clean) log_line("[%s] Client disconnected%s", tag, x);
    else if (err == CONN_STOPPED) log_line("[%s] Session closed because the server is shutting down%s", tag, x);
    else if (err == CONN_TIMEOUT) log_line("[%s] Connection closed: client silent for too long (timeout)%s", tag, x);
    else if (err == CONN_TOOLONG) log_error("[%s] Connection closed: malformed request (line too long)%s", tag, x);
    else if (err == CONN_FAILED) log_error("[%s] Connection interrupted: network error%s", tag, x);
    else log_line("[%s] Connection interrupted: the client closed it without saying goodbye%s", tag, x);
}
