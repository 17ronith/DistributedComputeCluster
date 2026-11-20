#include "scheduler.h"
#include "log.h"

#include <stdio.h>

static void send_data(struct conn *c, int id, const char *data, size_t n) {
    if (n == 0) return;
    line_sendf(c, "%s %d %zu", TXT_LOGDATA, id, n);
    buf_append(&c->out, data, n);   // raw bytes: output can contain anything
}

// LOGS <id> or LOGS <id> -f
void logs_request(int peer, int id, int follow) {
    struct peer *p = &g_peers[peer];
    struct job *j = job_get(id);
    if (!j) { line_sendf(&p->c, "%s No job with ID %d", TXT_ERR, id); return; }

    // First everything we've kept so far (the last 64 KB).
    send_data(&p->c, id, j->log.data, j->log.len);

    if (!follow) {
        line_sendf(&p->c, "%s %d", TXT_LOGEND, id);
        return;
    }
    if (job_is_over(j)) {
        line_sendf(&p->c, "%s %d -- Job %d finished (%s) --", TXT_LOGEND, id, id, job_state_name(j->state));
        return;
    }
    p->following = id;
    log_line("SCHEDULER", "Client '%s' following Job %d logs", p->user, id);
}

// UNFOLLOW <id>: the user pressed Ctrl+C.
void logs_unfollow(int peer, int id) {
    struct peer *p = &g_peers[peer];
    if (p->following != id) return;
    p->following = 0;
    log_line("SCHEDULER", "Client '%s' stopped following Job %d logs", p->user, id);
    line_sendf(&p->c, "%s %d", TXT_LOGEND, id);
}

void logs_new_output(const struct job *j, const char *data, size_t n) {
    for (int i = 0; i < MAX_PEERS; i++)
        if (g_peers[i].used && g_peers[i].kind == PEER_CLIENT && g_peers[i].following == j->id)
            send_data(&g_peers[i].c, j->id, data, n);
}

// The job ended: end every follow with a footer and give the prompt back.
void logs_job_over(const struct job *j) {
    for (int i = 0; i < MAX_PEERS; i++) {
        struct peer *p = &g_peers[i];
        if (!p->used || p->kind != PEER_CLIENT || p->following != j->id) continue;
        line_sendf(&p->c, "%s %d -- Job %d finished (%s) --",
                   TXT_LOGEND, j->id, j->id, job_state_name(j->state));
        p->following = 0;
    }
}