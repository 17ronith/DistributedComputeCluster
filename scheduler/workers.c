#include "scheduler.h"
#include "log.h"
 
#include <stdio.h>
#include <string.h>
 
static struct worker workers[MAX_WORKERS];
static int nworkers;
static int next_id = FIRST_WORKER_ID;
 
struct worker *worker_get(int id) {
    for (int k = 0; k < nworkers; k++)
        if (workers[k].id == id) return &workers[k];
    return NULL;
}
 
struct worker *worker_at(int index) {
    return index < nworkers ? &workers[index] : NULL;
}
 
static void set_state(struct worker *w, enum worker_state s, const char *why) {
    log_line("SCHEDULER", "Worker %d %s -> %s (%s)", w->id,
             worker_state_name(w->state), worker_state_name(s), why);
    w->state = s;
}
 
void worker_register(int peer, const struct msg_register *r) {
    // Use a new slot, or reuse a dead worker's once the table is full.
    struct worker *w = NULL;
    if (nworkers < MAX_WORKERS) w = &workers[nworkers++];
    else
        for (int k = 0; k < nworkers && !w; k++)
            if (workers[k].state == WORKER_DEAD) w = &workers[k];
    if (!w) {
        log_line("SCHEDULER", "Worker table full, refusing worker from %s", g_peers[peer].ip);
        peer_close(peer);
        return;
    }
 
    memset(w, 0, sizeof *w);
    w->id = next_id++;
    w->peer = peer;
    w->state = WORKER_ALIVE;
    w->cores = w->free_cores = (int)r->cores;
    w->ram_mb = w->free_ram = (int)r->ram_mb;
    w->gpu = w->free_gpu = (int)r->gpu;
    w->last_hb_ms = now_ms();
    g_peers[peer].worker_id = w->id;
 
    log_line("SCHEDULER", "Worker %d connected. Cores: %d, RAM: %dMB, GPU: %d",
             w->id, w->cores, w->ram_mb, w->gpu);
    struct msg_register_ack ack = { (uint32_t)w->id };
    frame_send(&g_peers[peer].c, MSG_REGISTER_ACK, &ack, sizeof ack);
    sched_request();
}
 
void worker_reserve(int id, const struct job *j) {
    struct worker *w = worker_get(id);
    if (!w) return;
    w->free_cores -= j->cores;
    w->free_ram -= j->ram_mb;
    w->free_gpu -= j->gpu;
    w->njobs++;
}
 
void worker_release(int id, const struct job *j) {
    struct worker *w = worker_get(id);
    if (!w) return;
    w->free_cores += j->cores;
    w->free_ram += j->ram_mb;
    w->free_gpu += j->gpu;
    w->njobs--;
}
 
void worker_heartbeat(int id, const char *payload, size_t len) {
    struct worker *w = worker_get(id);
    if (!w || len < sizeof(struct msg_heartbeat)) return;
    const struct msg_heartbeat *hb = (const void *)payload;
    w->cpu_load = hb->cpu_load_pct;
    w->last_hb_ms = now_ms();
    // Per-job telemetry and missed-heartbeat detection come in 4C/5D.
    sched_request();
}
 
void worker_drain(int id) {
    struct worker *w = worker_get(id);
    if (w && w->state != WORKER_DRAINING) set_state(w, WORKER_DRAINING, "drain requested on worker");
}
 
// The worker's connection closed.
void worker_lost(int id) {
    struct worker *w = worker_get(id);
    if (!w) return;
    w->peer = -1;
 
    if (w->state == WORKER_DRAINING) {
        // A drained worker leaving is normal: its jobs are already done.
        set_state(w, WORKER_DEAD, "finished draining and left");
        return;
    }
    set_state(w, WORKER_DEAD, "connection lost");
 
    // For now its running jobs simply fail. Section 4C replaces this with
    // rescuing them onto another worker.
    for (int jid = 1; jid <= job_count(); jid++) {
        struct job *j = job_get(jid);
        if (j->state != JOB_RUNNING || j->worker_id != id) continue;
        snprintf(j->reason, sizeof j->reason, "Worker %d disconnected", id);
        job_set_state(j, JOB_FAILED);
        send_event_to_user(j->user, "WARNING: Worker %d DEAD.", id);
        send_event_to_user(j->user, "Job %d FAILED. Reason: %s.", j->id, j->reason);
    }
    sched_request();
}
 
void worker_nodes(int peer) {
    struct conn *c = &g_peers[peer].c;
    line_sendf(c, "%s --- Cluster Status ---", TXT_LINE);
    line_sendf(c, "%s %-6s %-10s %-19s %-19s %-17s %s", TXT_LINE,
               "ID", "Status", "Cores (Free/Total)", "RAM (Free/Total)", "GPU (Free/Total)", "Jobs");
    for (int k = 0; k < nworkers; k++) {
        struct worker *w = &workers[k];
        char cores[32], ram[32], gpu[32];
        snprintf(cores, sizeof cores, "%d / %d", w->free_cores, w->cores);
        snprintf(ram, sizeof ram, "%d / %d", w->free_ram, w->ram_mb);
        snprintf(gpu, sizeof gpu, "%d / %d", w->free_gpu, w->gpu);
        line_sendf(c, "%s %-6d %-10s %-19s %-19s %-17s %d", TXT_LINE,
                   w->id, worker_state_name(w->state), cores, ram, gpu, w->njobs);
    }
    line_sendf(c, "%s ----------------------", TXT_LINE);
    line_sendf(c, "%s", TXT_END);
}
 