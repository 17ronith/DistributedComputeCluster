#include "scheduler.h"
#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// A heartbeat counts as missed this long after it was due. Without this
// margin, normal network delay would flip workers to SUSPECTED and back.
#define HEARTBEAT_GRACE_MS 500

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

// Send one event to every user with a job running on this worker (once each).
static void warn_owners(const struct worker *w, const char *fmt, ...) {
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);

    const char *told[64];
    int ntold = 0;
    for (int jid = 1; jid <= job_count(); jid++) {
        struct job *j = job_get(jid);
        if (j->state != JOB_RUNNING || j->worker_id != w->id) continue;
        int seen = 0;
        for (int k = 0; k < ntold; k++) seen |= strcmp(told[k], j->user) == 0;
        if (seen) continue;
        send_event_to_user(j->user, "%s", text);
        if (ntold < 64) told[ntold++] = j->user;
    }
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

    free(w->cached);   // a reused slot: forget the dead worker's cache list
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

int worker_has(const struct worker *w, const char *sha1) {
    if (!sha1 || !sha1[0]) return 0;
    for (int k = 0; k < w->ncached; k++)
        if (strcmp(w->cached[k].hex, sha1) == 0) return 1;
    return 0;
}

void worker_add_hash(struct worker *w, const char *sha1) {
    if (!sha1[0] || worker_has(w, sha1)) return;
    if (w->ncached == w->cached_cap) {
        w->cached_cap = w->cached_cap ? w->cached_cap * 2 : 16;
        w->cached = realloc(w->cached, (size_t)w->cached_cap * sizeof *w->cached);
        if (!w->cached) { perror("realloc"); abort(); }
    }
    memset(&w->cached[w->ncached], 0, sizeof w->cached[0]);
    snprintf(w->cached[w->ncached].hex, sizeof w->cached[0].hex, "%s", sha1);
    w->ncached++;
}

void worker_drop_hash(struct worker *w, const char *sha1) {
    for (int k = 0; k < w->ncached; k++)
        if (strcmp(w->cached[k].hex, sha1) == 0) {
            w->cached[k] = w->cached[--w->ncached];
            return;
        }
}

// The worker's full list: on connect, and after it evicts something.
void worker_inventory(int id, const char *payload, size_t len) {
    struct worker *w = worker_get(id);
    if (!w || len < sizeof(struct msg_inventory)) return;
    const struct msg_inventory *inv = (const void *)payload;
    if (len < sizeof *inv + (size_t)inv->count * sizeof(struct sha1_hex)) return;

    const struct sha1_hex *list = (const void *)(payload + sizeof *inv);
    w->ncached = 0;
    for (uint32_t k = 0; k < inv->count; k++) {
        char hex[OSN_SHA1_HEX];
        snprintf(hex, sizeof hex, "%.*s", OSN_SHA1_HEX - 1, list[k].hex);
        worker_add_hash(w, hex);
    }
    log_line("SCHEDULER", "Worker %d has %d program(s) cached", w->id, w->ncached);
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
    if (!w || w->state == WORKER_DEAD || len < sizeof(struct msg_heartbeat)) return;
    const struct msg_heartbeat *hb = (const void *)payload;
    if (len < sizeof *hb + (size_t)hb->njobs * sizeof(struct job_telem)) return;

    w->cpu_load = hb->cpu_load_pct;
    w->last_hb_ms = now_ms();

    // Save each job's live numbers, for "status" (5D).
    const struct job_telem *t = (const void *)(payload + sizeof *hb);
    for (uint32_t k = 0; k < hb->njobs; k++) {
        struct job *j = job_get(t[k].job_id);
        if (!j || j->worker_id != id || j->state != JOB_RUNNING) continue;
        j->rss_kb = (unsigned long)t[k].rss_kb;
        j->peak_kb = (unsigned long)t[k].peak_kb;
        j->faults = (unsigned long)t[k].faults;
        j->cpu_ms = (unsigned long)t[k].cpu_ms;
    }

    if (w->state == WORKER_SUSPECTED) {
        set_state(w, WORKER_ALIVE, "heartbeat received");
        warn_owners(w, "Worker %d is back (heartbeat received).", w->id);
    }
    sched_request();
}

void worker_drain(int id) {
    struct worker *w = worker_get(id);
    if (w && w->state != WORKER_DRAINING && w->state != WORKER_DEAD)
        set_state(w, WORKER_DRAINING, "drain requested on worker");
}

// Declare a worker DEAD and rescue every job that was running on it.
static void declare_dead(struct worker *w, const char *why) {
    warn_owners(w, "WARNING: Worker %d DEAD.", w->id);   // before the jobs move
    set_state(w, WORKER_DEAD, why);

    for (int jid = 1; jid <= job_count(); jid++) {
        struct job *j = job_get(jid);
        if (j->state == JOB_RUNNING && j->worker_id == w->id) job_rescue(j);
    }
    w->free_cores = w->free_ram = w->free_gpu = w->njobs = 0;

    // If its connection is somehow still open, close it, so the worker kills
    // its jobs and registers again as a new worker.
    int p = w->peer;
    w->peer = -1;
    if (p >= 0) peer_close(p);
    sched_request();
}

// The worker's connection closed. Unless it was a finished drain, we don't
// decide anything here: the missed-heartbeat timer does (SUSPECTED, then DEAD).
void worker_lost(int id) {
    struct worker *w = worker_get(id);
    if (!w || w->state == WORKER_DEAD) return;
    w->peer = -1;

    if (w->state == WORKER_DRAINING && w->njobs == 0) {
        set_state(w, WORKER_DEAD, "finished draining and left");   // not a failure
        return;
    }
    log_line("SCHEDULER", "Worker %d connection closed, waiting for heartbeats", w->id);
}

// Called from the main loop: count each worker's missed heartbeats.
void workers_check(void) {
    long t = now_ms();
    for (int k = 0; k < nworkers; k++) {
        struct worker *w = &workers[k];
        if (w->state == WORKER_DEAD) continue;

        long late = t - w->last_hb_ms - HEARTBEAT_GRACE_MS;
        int missed = late > 0 ? (int)(late / OSN_HEARTBEAT_MS) : 0;

        if (missed >= OSN_DEAD_MISSES) {
            char why[64];
            snprintf(why, sizeof why, "%d missed heartbeats", OSN_DEAD_MISSES);
            declare_dead(w, why);
        } else if (missed >= OSN_SUSPECT_MISSES && w->state == WORKER_ALIVE) {
            set_state(w, WORKER_SUSPECTED, "missed heartbeat");
            warn_owners(w, "WARNING: Worker %d SUSPECTED (missed heartbeat).", w->id);
        }
    }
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