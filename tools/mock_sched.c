#define _POSIX_C_SOURCE 200809L
#include "../common/net.h"
#include "../common/proto.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MOCK_MAX_PEERS 32

struct mock_peer {
    int used;
    int logged_in;
    int following;
    int follow_job;
    int follow_chunks;
    long long follow_started_ms;
    long long next_chunk_ms;
    long long next_event_ms;
    unsigned event_count;
    char username[OSN_MAX_USERNAME + 1];
    struct conn c;
};

static struct mock_peer peers[MOCK_MAX_PEERS];
static int next_job_id = 1;
static volatile sig_atomic_t stopping;

static long long now_ms(void)
{
    struct timespec t;
    (void)clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000LL + t.tv_nsec / 1000000LL;
}

static void on_signal(int sig)
{
    (void)sig;
    stopping = 1;
}

static void send_log_data(struct mock_peer *p, int id, const char *data, size_t n)
{
    line_sendf(&p->c, "%s %d %zu", TXT_LOGDATA, id, n);
    buf_append(&p->c.out, data, n);
}

static void send_line_block(struct mock_peer *p, const char *const *lines, size_t count)
{
    for (size_t i = 0; i < count; i++)
        line_sendf(&p->c, "%s %s", TXT_LINE, lines[i]);
    line_sendf(&p->c, "%s", TXT_END);
}

/* Mock cron templates: just enough to answer crons / cancel-cron the way the
   real scheduler does (it never injects jobs). */
#define MOCK_MAX_CRONS 16
static struct { int every; int cancelled; char cmd[128]; } mock_crons[MOCK_MAX_CRONS];
static int mock_ncrons;

static void handle_command(struct mock_peer *p, char *line)
{
    char *rest = strchr(line, ' ');
    if (rest != NULL)
        *rest++ = '\0';
    else
        rest = "";

    if (strcmp(line, TXT_USER) == 0) {
        size_t n = strlen(rest);
        if (n == 0 || n > OSN_MAX_USERNAME) {
            line_sendf(&p->c, "%s Invalid username", TXT_ERR);
            return;
        }
        snprintf(p->username, sizeof(p->username), "%s", rest);
        p->logged_in = 1;
        p->next_event_ms = now_ms() + 1000;
        line_sendf(&p->c, "%s %s", TXT_WELCOME, p->username);
        return;
    }
    if (!p->logged_in) {
        line_sendf(&p->c, "%s Log in first", TXT_ERR);
        return;
    }

    if (strcmp(line, TXT_NODES) == 0) {
        const char *rows[] = {
            "Cluster Status (mock scheduler)",
            "Worker 1001 [ALIVE] | Cores: 4/4 | RAM: 8192/8192 MB | GPU: 1/1 | Jobs: 0"
        };
        send_line_block(p, rows, sizeof(rows) / sizeof(rows[0]));
    } else if (strcmp(line, TXT_SUBMIT) == 0) {
        const char *every = strstr(rest, " -every ");
        if (every != NULL && mock_ncrons < MOCK_MAX_CRONS) {
            /* Like the real scheduler: a template with its own ID, not a job. */
            int n = mock_ncrons++;
            mock_crons[n].every = atoi(every + strlen(" -every "));
            snprintf(mock_crons[n].cmd, sizeof(mock_crons[n].cmd), "%.*s",
                     (int)strcspn(rest, " "), rest);
            line_sendf(&p->c, "%s %s %d %d", TXT_OK, TXT_CRON, n + 1, mock_crons[n].every);
        } else {
            int id = next_job_id++;
            line_sendf(&p->c, "%s %s %d QUEUED", TXT_OK, TXT_SUBMITTED, id);
        }
    } else if (strcmp(line, TXT_STATUS) == 0) {
        int id = atoi(rest);
        char row[256];
        snprintf(row, sizeof(row), "Job %d [QUEUED] (mock scheduler)", id);
        const char *rows[] = { row };
        send_line_block(p, rows, 1);
    } else if (strcmp(line, TXT_CANCEL) == 0) {
        int id = atoi(rest);
        line_sendf(&p->c, "%s Job %d cancelled (mock response)", TXT_OK, id);
        line_sendf(&p->c, "%s Job %d QUEUED -> CANCELLED (requested by %s)",
                   TXT_EVENT, id, p->username);
    } else if (strcmp(line, TXT_LOGS) == 0) {
        int id = atoi(rest);
        int follow = strstr(rest, "-f") != NULL;
        char data[128];
        snprintf(data, sizeof(data), "Mock output for job %d\n", id);
        send_log_data(p, id, data, strlen(data));
        if (follow) {
            p->following = 1;
            p->follow_job = id;
            p->follow_chunks = 0;
            p->follow_started_ms = now_ms();
            p->next_chunk_ms = p->follow_started_ms + 500;
        } else {
            line_sendf(&p->c, "%s %d", TXT_LOGEND, id);
        }
    } else if (strcmp(line, TXT_UNFOLLOW) == 0) {
        int id = atoi(rest);
        if (p->following && p->follow_job == id) {
            p->following = 0;
            line_sendf(&p->c, "%s %d -- Follow stopped by user --", TXT_LOGEND, id);
        }
    } else if (strcmp(line, TXT_MIGRATE) == 0) {
        line_sendf(&p->c, "%s Migrating Job %d off Worker 1001. It will resume from checkpoint #3. (mock)",
                   TXT_OK, atoi(rest));
    } else if (strcmp(line, TXT_CRONS) == 0) {
        if (mock_ncrons == 0) {
            const char *rows[] = { "Recurring jobs (mock): none" };
            send_line_block(p, rows, 1);
        } else {
            line_sendf(&p->c, "%s %-4s %-8s %-6s %-10s %-16s %s", TXT_LINE,
                       "ID", "Every", "Runs", "Status", "User", "Command");
            for (int k = 0; k < mock_ncrons; k++)
                line_sendf(&p->c, "%s %-4d %-7ds %-6d %-10s %-16s %s", TXT_LINE, k + 1,
                           mock_crons[k].every, 0, mock_crons[k].cancelled ? "cancelled" : "active",
                           p->username, mock_crons[k].cmd);
            line_sendf(&p->c, "%s", TXT_END);
        }
    } else if (strcmp(line, TXT_CANCEL_CRON) == 0) {
        int id = atoi(rest);
        if (id < 1 || id > mock_ncrons)
            line_sendf(&p->c, "%s No mock cron job with ID %d", TXT_ERR, id);
        else if (mock_crons[id - 1].cancelled)
            line_sendf(&p->c, "%s Cron %d is already cancelled", TXT_ERR, id);
        else {
            mock_crons[id - 1].cancelled = 1;
            line_sendf(&p->c, "%s Cron %d cancelled (mock)", TXT_OK, id);
        }
    } else {
        line_sendf(&p->c, "%s Unknown command '%s'", TXT_ERR, line);
    }
}

static void update_followers(struct mock_peer *p)
{
    if (!p->used)
        return;
    long long now = now_ms();

    /* Periodic events exercise the client's asynchronous receive path. */
    if (p->logged_in && p->next_event_ms > 0 && now >= p->next_event_ms) {
        p->event_count++;
        line_sendf(&p->c, "%s Mock scheduler periodic event %u for %s",
                   TXT_EVENT, p->event_count, p->username);
        p->next_event_ms = now + 1000;
    }

    if (!p->following)
        return;
    if (now >= p->next_chunk_ms && now - p->follow_started_ms < 2500) {
        char data[128];
        p->follow_chunks++;
        snprintf(data, sizeof(data), "Mock live chunk %d for job %d\n",
                 p->follow_chunks, p->follow_job);
        send_log_data(p, p->follow_job, data, strlen(data));
        p->next_chunk_ms = now + 500;
    }
    if (now - p->follow_started_ms >= 2500) {
        int id = p->follow_job;
        p->following = 0;
        line_sendf(&p->c, "%s %d -- Job %d finished (MOCK) --", TXT_LOGEND, id, id);
    }
}

static void close_peer(struct mock_peer *p)
{
    if (!p->used)
        return;
    conn_close(&p->c);
    memset(p, 0, sizeof(*p));
    p->c.fd = -1;
}

static int add_peer(int listen_fd)
{
    for (;;) {
        char ip[64];
        int fd = tcp_accept(listen_fd, ip, sizeof(ip));
        if (fd < 0)
            return 0;
        int slot;
        for (slot = 0; slot < MOCK_MAX_PEERS && peers[slot].used; slot++) {}
        if (slot == MOCK_MAX_PEERS) {
            close(fd);
            continue;
        }
        memset(&peers[slot], 0, sizeof(peers[slot]));
        peers[slot].used = 1;
        conn_init(&peers[slot].c, fd);
    }
}

static void usage(const char *prog)
{
    fprintf(stderr, "Usage: %s <tcp-port> [-discovery-port <port>]\n", prog);
}

int main(int argc, char **argv)
{
    if (argc < 2) { usage(argv[0]); return 2; }
    int port = atoi(argv[1]);
    int disc_port = OSN_DISCOVERY_DEFAULT_PORT;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-discovery-port") == 0 && i + 1 < argc)
            disc_port = atoi(argv[++i]);
        else { usage(argv[0]); return 2; }
    }
    if (port < 1 || port > 65535 || disc_port < 1 || disc_port > 65535) {
        usage(argv[0]);
        return 2;
    }

    net_init();
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    int listen_fd = tcp_listen((uint16_t)port);
    int udp_fd = discovery_open((uint16_t)disc_port);
    if (listen_fd < 0 || udp_fd < 0) {
        perror("mock scheduler socket");
        if (listen_fd >= 0) close(listen_fd);
        if (udp_fd >= 0) close(udp_fd);
        return 1;
    }
    printf("[MOCK] Listening TCP %d, discovery UDP %d\n", port, disc_port);
    fflush(stdout);

    while (!stopping) {
        struct pollfd fds[2 + MOCK_MAX_PEERS];
        int map[2 + MOCK_MAX_PEERS];
        int nfd = 0;
        fds[nfd] = (struct pollfd){ .fd = listen_fd, .events = POLLIN };
        map[nfd++] = -2;
        fds[nfd] = (struct pollfd){ .fd = udp_fd, .events = POLLIN };
        map[nfd++] = -3;
        for (int i = 0; i < MOCK_MAX_PEERS; i++) {
            if (!peers[i].used) continue;
            fds[nfd] = (struct pollfd){
                .fd = peers[i].c.fd,
                .events = POLLIN | (conn_pending(&peers[i].c) ? POLLOUT : 0)
            };
            map[nfd++] = i;
        }
        (void)poll(fds, (nfds_t)nfd, 100);

        for (int k = 0; k < nfd; k++) {
            if (map[k] == -2 && (fds[k].revents & POLLIN))
                (void)add_peer(listen_fd);
            else if (map[k] == -3 && (fds[k].revents & POLLIN))
                discovery_handle(udp_fd, (uint16_t)port);
            else if (map[k] >= 0) {
                struct mock_peer *p = &peers[map[k]];
                if (!p->used) continue;
                if (fds[k].revents & (POLLIN | POLLHUP | POLLERR)) {
                    int closed = conn_fill(&p->c) < 0;
                    char line[OSN_MAX_LINE];
                    int r = 0;
                    while (p->used && (r = line_next(&p->c, line, sizeof(line))) == 1)
                        handle_command(p, line);
                    if (closed || (p->used && r < 0)) {
                        close_peer(p);
                        continue;
                    }
                }
                if (p->used && conn_pending(&p->c) && conn_flush(&p->c) < 0)
                    close_peer(p);
            }
        }

        for (int i = 0; i < MOCK_MAX_PEERS; i++) {
            if (!peers[i].used) continue;
            update_followers(&peers[i]);
            if (conn_pending(&peers[i].c) && conn_flush(&peers[i].c) < 0)
                close_peer(&peers[i]);
        }
    }

    for (int i = 0; i < MOCK_MAX_PEERS; i++)
        close_peer(&peers[i]);
    close(listen_fd);
    close(udp_fd);
    return 0;
}
