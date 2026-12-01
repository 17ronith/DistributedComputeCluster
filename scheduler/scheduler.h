#ifndef SCHEDULER_H
#define SCHEDULER_H

#include <stdint.h>
#include <time.h>
#include "net.h"
#include "proto.h"

#define MAX_PEERS   256
#define MAX_WORKERS 256
#define FIRST_WORKER_ID 1001

enum algo { ALGO_FIFO, ALGO_PRIORITY };

struct job {
    int    id;
    char   user[OSN_MAX_USERNAME + 1];
    char   path[OSN_MAX_NAME];      // as typed: "./prog" (a file) or "ls" (a command)
    int    is_file;                 // 1 = send the file to the worker
    int    cores, ram_mb, time_s, gpu, prio;
    enum job_state state;
    int    worker_id;               // 0 = not on a worker
    int    attempts;                // how many times it has been started
    long   queued_ms;               // when it last entered QUEUED (for aging)
    int    exit_code, signal;
    char   reason[OSN_MAX_REASON];  // why it failed
    struct buf log;                 // last 64 KB of output

    // Live numbers from heartbeats (5D)
    unsigned long rss_kb, peak_kb, faults, cpu_ms;

    // Dependencies and groups (8)
    int    group;                   // 0 = no group
    int   *deps;                    // job IDs it waits for, fixed at submit
    int    ndeps;

    // The program's hash, remembered until the file changes (13) 
    char      sha1[OSN_SHA1_HEX];   // "" = not worked out yet, or unreadable
    long long hash_mtime, hash_size;
    int       resends;              // full resends after a cache miss, this attempt

    int    quota_logged;

    // Preemption (10)
    int    preemptible;             // may be killed to make room for a priority 1 job
    int    held_for;                // preempted for this job: wait until it has started
    int    stopping_on;             // worker still killing the old copy, don't go back there yet

    int    cron_id;                 // the cron template that spawned it, 0 = none (12)

    // Checkpoints and migration (14)
    struct buf ckpt;                // latest checkpoint the job wrote
    unsigned   ckpt_seq;            // its number, 0 = none yet
    long       ckpt_ms;             // when it arrived
    int        migrating;           // MIGRATE sent, waiting for the worker to stop it
    int        migrated_from;       // avoid this worker next time, if another qualifies
};

struct worker {
    int    id;
    int    peer;                    // index into the peer table, -1 if gone
    enum worker_state state;
    int    cores, ram_mb, gpu;      // what it offers
    int    free_cores, free_ram, free_gpu;
    int    njobs;
    uint32_t cpu_load;              // 0-100, from heartbeats
    long   last_hb_ms;

    // Program hashes this worker has cached (13)
    struct sha1_hex *cached;
    int    ncached, cached_cap;
};

enum peer_kind { PEER_NEW, PEER_CLIENT, PEER_WORKER };

struct peer {
    int    used;
    enum peer_kind kind;
    struct conn c;
    char   ip[64];
    char   user[OSN_MAX_USERNAME + 1];   // clients: "" until USER arrives
    int    worker_id;                    // workers: 0 until registered
    int    following;                    // clients: job ID in "logs -f", 0 if none
};

//    shared state (defined in main.c)   
extern enum algo   g_algo;
extern struct peer g_peers[MAX_PEERS];

static inline long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

// conn.c: connections and messages
void peer_accept(int listen_fd);
void peer_readable(int i);
void peer_close(int i);
void send_event_to_user(const char *user, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

// jobs.c: the job table
struct job *job_get(int id);
int  job_count(void);                         // highest job id so far
int  jobs_queued(void);                       // how many are QUEUED right now
int  job_is_over(const struct job *j);        // COMPLETED, FAILED, CANCELLED or FAILED_PERMANENT
void job_submit(int peer, const char *args);  // handles a SUBMIT line
void job_set_state(struct job *j, enum job_state s);
void job_add_output(struct job *j, const char *data, size_t n);
void job_finished(int worker_id, const struct msg_job_done *d);
void job_ended(struct job *j);                // call whenever a job reaches a final state
void job_rescue(struct job *j);               // its worker died: RUNNING -> LOST -> QUEUED
void job_cancel(int peer, int id);            // handles a CANCEL line
void job_status(int peer, int id);            // handles a STATUS line
struct job *job_spawn(const struct job *tmpl);   // new QUEUED/WAITING job copied from tmpl
void job_requeue(struct job *j);              // RUNNING -> QUEUED, no attempt used (10, 14)

//    cron.c: recurring jobs (section 12)
void cron_add(int peer, const struct job *tmpl, int every_s);
void cron_tick(void);                         // main loop: inject copies that are due
void cron_list(int peer);                     // handles a CRONS line
void cron_cancel(int peer, int id);           // handles a CANCEL_CRON line

//    ckpt.c: checkpoints and migration (section 14)
void ckpt_store(int worker_id, const char *payload, size_t len);
int  ckpt_send(const struct job *j, const struct worker *w);   // 1 = a checkpoint was sent
void ckpt_status(struct conn *c, const struct job *j);
void job_migrate(int peer, int id);           // handles a MIGRATE line
int  migrate_done(struct job *j);             // the worker stopped it: 1 = requeued

//    logs.c: "logs" and "logs -f" (section 6)   
void logs_request(int peer, int id, int follow);
void logs_unfollow(int peer, int id);
void logs_new_output(const struct job *j, const char *data, size_t n);
void logs_job_over(const struct job *j);      // ends everyone's follow with a footer

//    deps.c: dependencies and groups (section 8)   
int  deps_parse(const char *list, int **out, char *err, size_t errlen);
void deps_after_submit(struct job *j);        // its dependencies may already be done
void deps_job_over(const struct job *done);   // wake or cancel jobs waiting on it

//    workers.c: the worker table   
struct worker *worker_get(int id);
struct worker *worker_at(int index);          // for loops: NULL past the end
void worker_register(int peer, const struct msg_register *r);
void worker_reserve(int id, const struct job *j);   // take the job's cores/RAM/GPUs
void worker_release(int id, const struct job *j);   // give them back
void worker_heartbeat(int id, const char *payload, size_t len);
void worker_drain(int id);
void worker_lost(int id);                     // its connection closed
void workers_check(void);                     // missed heartbeats (main loop)
int  worker_has(const struct worker *w, const char *sha1);   // cached there? (13)
void worker_add_hash(struct worker *w, const char *sha1);
void worker_drop_hash(struct worker *w, const char *sha1);
void worker_inventory(int id, const char *payload, size_t len);
void worker_nodes(int peer);                  // handles a NODES line

//    scheduler.c: deciding where jobs run   
void sched_request(void);                     // "something changed, try soon"
void sched_maybe_run(void);                   // runs a pass if needed (main loop)
void sched_cache_miss(int worker_id, const struct msg_cache_ref *m);   // resend the file (13)

#endif 