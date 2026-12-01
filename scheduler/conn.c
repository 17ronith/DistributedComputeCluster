#include "scheduler.h"
#include "log.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void peer_accept(int listen_fd) {
    for (;;) {
        char ip[64] = "";
        int fd = tcp_accept(listen_fd, ip, sizeof ip);
        if (fd < 0) return;

        int i = 0;
        while (i < MAX_PEERS && g_peers[i].used) i++;
        if (i == MAX_PEERS) {
            log_line("SCHEDULER", "Too many connections, refusing %s", ip);
            close(fd);
            continue;
        }
        memset(&g_peers[i], 0, sizeof g_peers[i]);
        g_peers[i].used = 1;
        g_peers[i].kind = PEER_NEW;
        conn_init(&g_peers[i].c, fd);
        snprintf(g_peers[i].ip, sizeof g_peers[i].ip, "%s", ip);
    }
}

void peer_close(int i) {
    struct peer *p = &g_peers[i];
    if (!p->used) return;
    if (p->kind == PEER_WORKER && p->worker_id) worker_lost(p->worker_id);
    if (p->kind == PEER_CLIENT && p->user[0])
        log_line("SCHEDULER", "Client '%s' disconnected", p->user);
    conn_close(&p->c);
    p->used = 0;
}

void send_event_to_user(const char *user, const char *fmt, ...) {
    char text[OSN_MAX_LINE - 16];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    // Everyone logged in under that name gets it (the spec allows two "kg"s).
    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer *p = &g_peers[i];
        if (p->used && p->kind == PEER_CLIENT && strcmp(p->user, user) == 0)
            line_sendf(&p->c, "%s %s", TXT_EVENT, text);
    }
}

// 1 to 31 characters of letters, digits, _ - and .
static int valid_username(const char *s) {
    size_t n = strlen(s);
    if (n < 1 || n > OSN_MAX_USERNAME) return 0;
    for (size_t k = 0; k < n; k++)
        if (!isalnum((unsigned char)s[k]) && s[k] != '_' && s[k] != '-' && s[k] != '.')
            return 0;
    return 1;
}

static void handle_user(int i, const char *name) {
    struct peer *p = &g_peers[i];
    if (!valid_username(name)) {
        line_sendf(&p->c, "%s Invalid username", TXT_ERR);
        return;
    }
    snprintf(p->user, sizeof p->user, "%s", name);
    p->kind = PEER_CLIENT;
    log_line("SCHEDULER", "Client '%s' logged in from %s", p->user, p->ip);
    line_sendf(&p->c, "%s %s", TXT_WELCOME, p->user);
}

// One line from a client: "COMMAND rest-of-line".
static void handle_client_line(int i, char *line) {
    struct peer *p = &g_peers[i];
    char *rest = strchr(line, ' ');
    if (rest) *rest++ = '\0';
    else rest = "";

    if (strcmp(line, TXT_USER) == 0) { handle_user(i, rest); return; }
    if (!p->user[0]) { line_sendf(&p->c, "%s Log in first", TXT_ERR); return; }

    if (strcmp(line, TXT_SUBMIT) == 0) job_submit(i, rest);
    else if (strcmp(line, TXT_STATUS) == 0) job_status(i, atoi(rest));
    else if (strcmp(line, TXT_NODES) == 0) worker_nodes(i);
    else if (strcmp(line, TXT_LOGS) == 0) logs_request(i, atoi(rest), strstr(rest, "-f") != NULL);
    else if (strcmp(line, TXT_UNFOLLOW) == 0) logs_unfollow(i, atoi(rest));
    else if (strcmp(line, TXT_CANCEL) == 0) job_cancel(i, atoi(rest));
    else if (strcmp(line, TXT_MIGRATE) == 0) job_migrate(i, atoi(rest));
    else if (strcmp(line, TXT_CRONS) == 0) cron_list(i);
    else if (strcmp(line, TXT_CANCEL_CRON) == 0) cron_cancel(i, atoi(rest));
    else
        line_sendf(&p->c, "%s Unknown command '%s'", TXT_ERR, line);
}

static void handle_worker_frame(int i, uint32_t type, struct buf *pl) {
    struct peer *p = &g_peers[i];

    if (!p->worker_id) {
        // Before registering, the only thing a worker may send is REGISTER.
        if (type == MSG_REGISTER && pl->len == sizeof(struct msg_register))
            worker_register(i, (const struct msg_register *)pl->data);
        else
            peer_close(i);
        return;
    }

    switch (type) {
    case MSG_HEARTBEAT:
        worker_heartbeat(p->worker_id, pl->data, pl->len);
        break;
    case MSG_JOB_OUTPUT:
        if (pl->len >= sizeof(struct msg_job_hdr)) {
            const struct msg_job_hdr *h = (const void *)pl->data;
            struct job *j = job_get(h->job_id);
            if (j && j->worker_id == p->worker_id)
                job_add_output(j, pl->data + sizeof *h, pl->len - sizeof *h);
        }
        break;
    case MSG_JOB_DONE:
        if (pl->len == sizeof(struct msg_job_done))
            job_finished(p->worker_id, (const struct msg_job_done *)pl->data);
        break;
    case MSG_DRAIN:
        worker_drain(p->worker_id);
        break;
    case MSG_CACHE_INVENTORY:
        worker_inventory(p->worker_id, pl->data, pl->len);
        break;
    case MSG_CACHE_MISS:
        if (pl->len == sizeof(struct msg_cache_ref))
            sched_cache_miss(p->worker_id, (const struct msg_cache_ref *)pl->data);
        break;
    case MSG_CHECKPOINT_UP:
        ckpt_store(p->worker_id, pl->data, pl->len);
        break;
    default:
        break;
    }
}

void peer_readable(int i) {
    struct peer *p = &g_peers[i];
    int closed = conn_fill(&p->c) < 0;

    // A new connection's first line says whether it's a worker or a client.
    if (p->kind == PEER_NEW) {
        char line[OSN_MAX_LINE];
        int r = line_next(&p->c, line, sizeof line);
        if (r < 0) { peer_close(i); return; }
        if (r == 1) {
            if (strcmp(line, TXT_WORKER_HELLO) == 0) p->kind = PEER_WORKER;
            else if (strncmp(line, TXT_USER " ", 5) == 0) handle_user(i, line + 5);
            else { peer_close(i); return; }
        }
    }

    if (p->kind == PEER_CLIENT) {
        char line[OSN_MAX_LINE];
        int r = 0;
        while (p->used && (r = line_next(&p->c, line, sizeof line)) == 1)
            handle_client_line(i, line);
        if (p->used && r < 0) { peer_close(i); return; }
    } else if (p->kind == PEER_WORKER) {
        struct buf pl = {0};
        uint32_t type;
        int r = 0;
        while (p->used && (r = frame_next(&p->c, &type, &pl)) == 1)
            handle_worker_frame(i, type, &pl);
        buf_free(&pl);
        if (p->used && r < 0) { peer_close(i); return; }
    }

    if (closed && p->used) peer_close(i);
}