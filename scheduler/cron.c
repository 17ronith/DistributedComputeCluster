// Recurring (cron) jobs, section 12. A template is not a job: a timer drops a
// fresh copy of it into the normal queue every <every> seconds.
#include "scheduler.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct cron {
    int        id;              // own numbering, separate from job IDs, from 1
    int        every_s;
    int        runs;            // copies injected so far
    int        cancelled;
    long       next_ms;         // when the next copy is due
    struct job tmpl;            // command, resources and user for every copy
};

static struct cron *crons;
static int ncrons, cap;

static struct cron *cron_get(int id) {
    return (id >= 1 && id <= ncrons) ? &crons[id - 1] : NULL;
}

// Drop one copy into the queue. It goes through the same 1024 cap as a submit.
static void inject(struct cron *c) {
    c->next_ms += c->every_s * 1000L;
    if (jobs_queued() >= OSN_QUEUE_CAPACITY) {
        log_line("SCHEDULER", "Cron %d: queue full (%d jobs), skipping this run", c->id, OSN_QUEUE_CAPACITY);
        send_event_to_user(c->tmpl.user, "Cron %d skipped a run: the job queue is full.", c->id);
        return;
    }
    struct job *j = job_spawn(&c->tmpl);
    c->runs++;
    log_line("SCHEDULER", "Cron %d injected Job %d (run #%d)", c->id, j->id, c->runs);
    send_event_to_user(j->user, "Cron %d injected Job %d (run #%d).", c->id, j->id, c->runs);
}

// SUBMIT ... -every N: register the template, reply, and inject the first copy now.
void cron_add(int peer, const struct job *tmpl, int every_s) {
    if (ncrons == cap) {
        cap = cap ? cap * 2 : 16;
        crons = realloc(crons, (size_t)cap * sizeof *crons);
        if (!crons) { perror("realloc"); abort(); }
    }
    struct cron *c = &crons[ncrons];
    memset(c, 0, sizeof *c);
    c->id = ++ncrons;
    c->every_s = every_s;
    c->tmpl = *tmpl;
    c->tmpl.cron_id = c->id;
    c->next_ms = now_ms();

    log_line("SCHEDULER", "Cron %d registered by %s: %s every %d s", c->id, tmpl->user, tmpl->path, every_s);
    line_sendf(&g_peers[peer].c, "%s %s %d %d", TXT_OK, TXT_CRON, c->id, every_s);
    inject(c);
}

// Called from the main loop. Copies are due on schedule even if the last one is still running.
void cron_tick(void) {
    long t = now_ms();
    for (int k = 0; k < ncrons; k++) {
        struct cron *c = &crons[k];
        if (c->cancelled) continue;
        while (t >= c->next_ms) inject(c);   // catches up if the loop was ever slow
    }
}

// CRONS: id, interval, runs so far, user and command.
void cron_list(int peer) {
    struct conn *conn = &g_peers[peer].c;
    if (ncrons == 0) {
        line_sendf(conn, "%s No recurring jobs.", TXT_LINE);
        line_sendf(conn, "%s", TXT_END);
        return;
    }
    line_sendf(conn, "%s %-4s %-8s %-6s %-10s %-16s %s", TXT_LINE, "ID", "Every", "Runs", "Status", "User", "Command");
    for (int k = 0; k < ncrons; k++) {
        const struct cron *c = &crons[k];
        char every[16];
        snprintf(every, sizeof every, "%ds", c->every_s);
        line_sendf(conn, "%s %-4d %-8s %-6d %-10s %-16s %s", TXT_LINE, c->id, every, c->runs,
                   c->cancelled ? "cancelled" : "active", c->tmpl.user, c->tmpl.path);
    }
    line_sendf(conn, "%s", TXT_END);
}

// CANCEL_CRON <id>: stops future copies only. Queued or running copies stay.
void cron_cancel(int peer, int id) {
    struct peer *p = &g_peers[peer];
    struct cron *c = cron_get(id);
    if (!c) { line_sendf(&p->c, "%s No cron template with ID %d", TXT_ERR, id); return; }
    if (strcmp(c->tmpl.user, p->user) != 0) {
        line_sendf(&p->c, "%s Cron %d belongs to %s", TXT_ERR, id, c->tmpl.user);
        return;
    }
    if (c->cancelled) { line_sendf(&p->c, "%s Cron %d is already cancelled", TXT_ERR, id); return; }

    c->cancelled = 1;
    log_line("SCHEDULER", "Cron %d cancelled by %s after %d run(s)", id, p->user, c->runs);
    line_sendf(&p->c, "%s Cron %d cancelled after %d run(s). Jobs already queued or running are left alone.",
               TXT_OK, id, c->runs);
}
