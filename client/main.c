#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#ifdef __linux__
#define _GNU_SOURCE
#endif

#include "ui.h"
#include "cmds.h"
#include "session.h"
#include "incoming.h"
#include "../common/proto.h"
#include "../common/net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <poll.h>
#include <errno.h>
#include <time.h>

static volatile sig_atomic_t g_sigint = 0;

static void handle_sigint(int signo)
{
    (void)signo;
    g_sigint = 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [<scheduler_ip> <scheduler_port>] [-user <username>] [-discovery-port <port>]\n",
            prog);
    exit(1);
}

static int parse_port(const char *s)
{
    if (s == NULL || *s == '\0') return -1;
    char *end;
    long v = strtol(s, &end, 10);
    if (*end != '\0' || v < 1 || v > 65535) return -1;
    return (int)v;
}

int main(int argc, char *argv[])
{
    const char *cli_ip = NULL;
    int cli_port = -1;
    const char *cli_user = NULL;
    int disc_port = OSN_DISCOVERY_DEFAULT_PORT;

    int i = 1;
    while (i < argc) {
        if (strcmp(argv[i], "-user") == 0) {
            if (i + 1 >= argc) usage(argv[0]);
            cli_user = argv[++i];
        } else if (strcmp(argv[i], "-discovery-port") == 0) {
            if (i + 1 >= argc) usage(argv[0]);
            disc_port = parse_port(argv[++i]);
            if (disc_port < 0) usage(argv[0]);
        } else if (argv[i][0] != '-') {
            if (cli_ip == NULL && i + 1 < argc && argv[i + 1][0] != '-') {
                cli_ip = argv[i++];
                cli_port = parse_port(argv[i]);
                if (cli_port < 0) usage(argv[0]);
            } else {
                usage(argv[0]);
            }
        } else {
            usage(argv[0]);
        }
        i++;
    }

    net_init();
    ui_init();

    /*
     * stdin is multiplexed with the scheduler socket using poll().  The
     * stdio default buffer can read several piped command lines at once;
     * poll() then sees an empty kernel pipe while later commands remain
     * hidden in stdin's userspace buffer.  Keep stdin unbuffered so every
     * fgets() consumes only bytes that poll() has made available.
     */
    if (setvbuf(stdin, NULL, _IONBF, 0) != 0) {
        fprintf(stderr, "[Client] Warning: could not disable stdin buffering\n");
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);

    struct session session;
    if (session_init(&session, cli_ip, cli_port, cli_user, disc_port) < 0) {
        return 1;
    }

    int interactive = isatty(STDIN_FILENO);
    ui_set_interactive(interactive);
    if (interactive) {
        ui_show_prompt();
    }

    int stdin_eof = 0;
    int reconnect_needed = 0;
    int user_requested_exit = 0;

restart_session_loop:
    while (session.connected) {
        if (g_sigint) {
            g_sigint = 0;
            if (session.following_job > 0) {
                if (!session.unfollow_sent) {
                    line_sendf(&session.conn, "%s %d", TXT_UNFOLLOW, session.following_job);
                    (void)conn_flush(&session.conn);
                    session.unfollow_sent = 1;
                }
            } else {
                ui_hide_prompt();
                printf("\n");
                if (interactive)
                    ui_show_prompt();
            }
        }

        struct pollfd pfds[2];
        int nfds = 0;
        int stdin_idx = -1;

        if (!stdin_eof && !session.pending_request && session.following_job == 0) {
            stdin_idx = nfds;
            pfds[nfds].fd = STDIN_FILENO;
            pfds[nfds].events = POLLIN;
            nfds++;
        }

        int sock_idx = nfds;
        pfds[sock_idx].fd = session.conn.fd;
        pfds[sock_idx].events = POLLIN;
        if (conn_pending(&session.conn)) {
            pfds[sock_idx].events |= POLLOUT;
        }
        nfds++;

        int timeout_ms = 100;
        int ret = poll(pfds, (nfds_t)nfds, timeout_ms);
        if (ret < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            reconnect_needed = 1;
            session.connected = 0;
            break;
        }

        /* Socket I/O */
        if (pfds[sock_idx].revents & POLLOUT) {
            if (conn_flush(&session.conn) < 0) {
                fprintf(stderr, "[Client] Connection write error\n");
                reconnect_needed = 1;
                session.connected = 0;
                break;
            }
        }

        if (pfds[sock_idx].revents & (POLLIN | POLLHUP | POLLERR)) {
            int n = conn_fill(&session.conn);
            if (incoming_process(&session) < 0) {
                fprintf(stderr, "[Client] Protocol error from scheduler\n");
                reconnect_needed = 1;
                session.connected = 0;
                break;
            }
            if (n < 0) {
                printf("[Client] Connection closed by scheduler.\n");
                reconnect_needed = 1;
                session.connected = 0;
                break;
            }
        }

        /* Check request timeout (5 seconds) */
        if (session.pending_request && session.following_job == 0) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            time_t el = now.tv_sec - session.req_time.tv_sec;
            if (now.tv_nsec < session.req_time.tv_nsec) el--;
            if (el >= 5) {
                printf("[Client] No reply from scheduler (timed out).\n");
                session.pending_request = 0;
                if (interactive) {
                    ui_show_prompt();
                }
            }
        }

        /* Stdin I/O */
        if (!stdin_eof && !session.pending_request && stdin_idx >= 0 &&
            (pfds[stdin_idx].revents & POLLIN)) {
            char in_buf[4096];
            if (fgets(in_buf, sizeof(in_buf), stdin) == NULL) {
                stdin_eof = 1;
                if (interactive) {
                    printf("\n");
                    user_requested_exit = 1;
                    break;
                }
            } else {
                /* The prompt has been consumed; replies/events may redraw it. */
                ui_hide_prompt();
                size_t l = strlen(in_buf);
                while (l > 0 && (in_buf[l - 1] == '\n' || in_buf[l - 1] == '\r')) {
                    in_buf[--l] = '\0';
                }

                char out_cmd[4096];
                char err_msg[256];
                int cmd_rc = cmd_process(in_buf, out_cmd, sizeof(out_cmd), err_msg, sizeof(err_msg));

                if (cmd_rc == 1) {
                    if (session_send(&session, out_cmd) < 0) {
                        ui_error("Could not send command to scheduler");
                        if (interactive) ui_show_prompt();
                    }
                } else if (cmd_rc == 0) {
                    if (interactive) {
                        ui_show_prompt();
                    }
                } else if (cmd_rc == -1) {
                    ui_error(err_msg);
                    if (interactive) {
                        ui_show_prompt();
                    }
                } else if (cmd_rc == -2) {
                    /* exit / quit */
                    user_requested_exit = 1;
                    break;
                }
            }
        }

        /* If piped stdin reached EOF, wait up to 2s for outstanding replies */
        if (stdin_eof && !interactive) {
            if (session.pending_request) {
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                time_t el = now.tv_sec - session.req_time.tv_sec;
                if (now.tv_nsec < session.req_time.tv_nsec) el--;
                if (el >= 2) {
                    break;
                }
            } else {
                break;
            }
        }
    }

    if (reconnect_needed && !user_requested_exit && (interactive || !stdin_eof)) {
        ui_info("Scheduler connection lost; reconnecting and logging in again...");
        while (session_reconnect(&session) < 0) {
            sleep(2);
        }
        ui_info("Reconnected. Previous log-follow session, if any, has ended.");
        reconnect_needed = 0;
        if (interactive) ui_show_prompt();
        goto restart_session_loop;
    }

    session_close(&session);
    return 0;
}
