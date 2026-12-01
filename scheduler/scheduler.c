#include "scheduler.h"
#include "log.h"
#include "sha1.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_RESENDS 3   // cache misses in a row before we give up on a job

static int  requested;
static long last_pass_ms;
static long pass_now;   // the time the current pass started, for aging

void sched_request(void) { requested = 1; }

// Priority after aging: 1 better every 10 s in the queue, never better than 1.
static int effective_prio(const struct job *j) {
    int p = j->prio - (int)((pass_now - j->queued_ms) / (OSN_AGING_SECONDS * 1000L));
    return p < 1 ? 1 : p;
}

// Step 1. FIFO: submission order. PRIORITY: best effective priority, then oldest.
static int compare_jobs(const void *a, const void *b) {
    const struct job *x = *(struct job *const *)a, *y = *(struct job *const *)b;
    if (g_algo == ALGO_PRIORITY) {
        int px = effective_prio(x), py = effective_prio(y);
        if (px != py) return px - py;
    }
    return x->id - y->id;   // lower ID = submitted earlier
}

// Could this worker take j at all? peer >= 0: its connection is still open (it
// may have just closed and not been declared DEAD yet). stopping_on: it is
// still killing a preempted copy of j, and two copies can't share /tmp/osn_job_<id>.
static int usable(const struct worker *w, const struct job *j) {
    return w->state == WORKER_ALIVE && w->peer >= 0 && w->id != j->stopping_on;
}

static int fits(const struct worker *w, const struct job *j) {
    return usable(w, j) && w->free_cores >= j->cores &&
           w->free_ram >= j->ram_mb && w->free_gpu >= j->gpu;
}

 // The job's program hash, or NULL for a PATH command or an unreadable file Hashing a big file every pass would be slow, so we only redo it when the file's size or modification time changes
static const char *job_hash(struct job *j) {
    if (!j->is_file) return NULL;
    struct stat st;
    if (stat(j->path, &st) != 0) { j->sha1[0] = '\0'; return NULL; }
    if (j->sha1[0] && j->hash_mtime == (long long)st.st_mtime && j->hash_size == (long long)st.st_size)
        return j->sha1;
    if (sha1_file(j->path, j->sha1) != 0) { j->sha1[0] = '\0'; return NULL; }
    j->hash_mtime = (long long)st.st_mtime;
    j->hash_size = (long long)st.st_size;
    return j->sha1;
}

// Step 3: idle > program cached > lowest CPU (4D) > fewest jobs > older worker.
static int better(const struct worker *a, const struct worker *b, const char *hash) {
    int ia = a->njobs == 0, ib = b->njobs == 0;
    if (ia != ib) return ia;
    int ca = worker_has(a, hash), cb = worker_has(b, hash);
    if (ca != cb) return ca;
    if (a->cpu_load != b->cpu_load) return a->cpu_load < b->cpu_load;
    if (a->njobs != b->njobs) return a->njobs < b->njobs;
    return a->id < b->id;
}

// Log why the winner won, in the spec's words.
static void log_choice(const struct job *j, const struct worker *best,
                       const struct worker *second, const char *hash) {
    if (!second) {
        log_line("SCHEDULER", "Job %d -> Worker %d (only worker with enough free resources)", j->id, best->id);
        return;
    }
    int ib = best->njobs == 0, is = second->njobs == 0;
    char why[128];
    if (ib != is)
        snprintf(why, sizeof why, "idle vs busy");
    else if (worker_has(best, hash) != worker_has(second, hash))
        snprintf(why, sizeof why, "binary cached vs not cached, both %s", ib ? "idle" : "busy");
    else if (best->cpu_load != second->cpu_load)
        snprintf(why, sizeof why, "CPU %u%% vs %u%%", best->cpu_load, second->cpu_load);
    else
        snprintf(why, sizeof why, "same CPU %u%%, %d vs %d jobs", best->cpu_load, best->njobs, second->njobs);
    log_line("SCHEDULER", "Job %d -> Worker %d (chosen over %d: %s)", j->id, best->id, second->id, why);
}

static const char *base_name(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

// Send the whole file in 64 KB pieces. 0 = sent, -1 = couldn't read it.
static int send_file(struct conn *c, const struct job *j, const char *hash) {
    int fd = open(j->path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) < 0) { close(fd); return -1; }

    struct msg_file_begin fb;
    memset(&fb, 0, sizeof fb);
    snprintf(fb.sha1, sizeof fb.sha1, "%s", hash);
    snprintf(fb.name, sizeof fb.name, "%s", base_name(j->path));
    fb.size = (uint64_t)st.st_size;
    frame_send(c, MSG_FILE_BEGIN, &fb, sizeof fb);

    char chunk[OSN_FILE_CHUNK];
    ssize_t n;
    while ((n = read(fd, chunk, sizeof chunk)) > 0)
        frame_send(c, MSG_FILE_CHUNK, chunk, (uint32_t)n);
    close(fd);

    struct sha1_hex end;
    memset(&end, 0, sizeof end);
    snprintf(end.hex, sizeof end.hex, "%s", hash);
    frame_send(c, MSG_FILE_END, &end, sizeof end);
    return n < 0 ? -1 : 0;
}

// Get the program to the worker: the whole file the first time (or when
// force is set), otherwise a tiny "you already have it". 0 = done, -1 = failed.
static int send_program(struct job *j, struct worker *w, int force) {
    if (!j->is_file) return 0;   // a PATH command like ls: nothing to send
    struct conn *c = &g_peers[w->peer].c;
    const char *hash = job_hash(j);
    if (!hash) return -1;

    if (!force && worker_has(w, hash)) {
        struct msg_cache_ref hint;
        memset(&hint, 0, sizeof hint);
        hint.job_id = j->id;
        snprintf(hint.sha1, sizeof hint.sha1, "%s", hash);
        frame_send(c, MSG_CACHED_HINT, &hint, sizeof hint);
        log_line("SCHEDULER", "Job %d: %s already cached (sha1 %.4s...) on Worker %d, not sending",
                 j->id, j->path, hash, w->id);
        return 0;
    }
    if (send_file(c, j, hash) < 0) return -1;
    log_line("SCHEDULER", "Job %d: sent %s (%lld bytes, sha1 %.4s...) -> Worker %d",
             j->id, j->path, j->hash_size, hash, w->id);
    worker_add_hash(w, hash);
    return 0;
}

static void send_assign(struct job *j, struct worker *w) {
    struct msg_assign_job a;
    memset(&a, 0, sizeof a);
    a.job_id = j->id;
    a.cores = (uint32_t)j->cores;
    a.ram_mb = (uint32_t)j->ram_mb;
    a.time_s = (uint32_t)j->time_s;
    a.gpu = (uint32_t)j->gpu;
    a.prio = (uint32_t)j->prio;
    a.flags = j->is_file ? JOBF_HAS_BINARY : 0;
    if (j->ckpt_seq) a.flags |= JOBF_HAS_CHECKPOINT;
    if (j->preemptible) a.flags |= JOBF_PREEMPTIBLE;
    if (j->is_file) snprintf(a.sha1, sizeof a.sha1, "%s", j->sha1);
    snprintf(a.name, sizeof a.name, "%s", j->is_file ? base_name(j->path) : j->path);
    frame_send(&g_peers[w->peer].c, MSG_ASSIGN_JOB, &a, sizeof a);
}

// A job that had already been given to a worker can't go ahead after all.
static void fail_running(struct job *j, const char *why) {
    worker_release(j->worker_id, j);
    snprintf(j->reason, sizeof j->reason, "%s", why);
    job_set_state(j, JOB_FAILED);
    send_event_to_user(j->user, "Job %d FAILED. Reason: %s.", j->id, j->reason);
    job_ended(j);
    sched_request();
}

// After a worker is chosen: the saved checkpoint first (14), then the binary or
// the "already cached" hint (13), then the job itself.
static void start_job(struct job *j, struct worker *w) {
    ckpt_send(j, w);
    if (send_program(j, w, 0) < 0) {
        snprintf(j->reason, sizeof j->reason, "Scheduler couldn't read %.150s", j->path);
        job_set_state(j, JOB_FAILED);
        send_event_to_user(j->user, "Job %d FAILED. Reason: %s.", j->id, j->reason);
        job_ended(j);   // cancels anything waiting on it
        return;
    }
    send_assign(j, w);

    worker_reserve(w->id, j);
    j->worker_id = w->id;
    j->attempts++;
    j->resends = 0;
    j->migrated_from = 0;
    job_set_state(j, JOB_RUNNING);
    if (j->attempts > 1)   // a rescued job says which try this is (4C)
        send_event_to_user(j->user, "Job %d (attempt %d) RUNNING on Worker %d.", j->id, j->attempts, w->id);
    else
        send_event_to_user(j->user, "Job %d RUNNING on Worker %d.", j->id, w->id);
}

// The worker said it doesn't have a file we thought it had (deleted or evicted). Forget that, send the whole file, and assign the job again. This doesn't count as a failed attempt
void sched_cache_miss(int worker_id, const struct msg_cache_ref *m) {
    struct worker *w = worker_get(worker_id);
    struct job *j = job_get(m->job_id);
    if (!w || w->peer < 0 || !j || j->state != JOB_RUNNING || j->worker_id != worker_id) return;

    char hash[OSN_SHA1_HEX];
    snprintf(hash, sizeof hash, "%.*s", OSN_SHA1_HEX - 1, m->sha1);
    worker_drop_hash(w, hash);
    log_line("SCHEDULER", "Job %d: Worker %d no longer has %s (sha1 %.4s...), sending it again",
             j->id, worker_id, j->path, hash);

    if (++j->resends > MAX_RESENDS) { fail_running(j, "Program file transfer kept failing"); return; }
    if (send_program(j, w, 1) < 0) {
        char why[OSN_MAX_REASON];
        snprintf(why, sizeof why, "Scheduler couldn't read %.150s", j->path);
        fail_running(j, why);
        return;
    }
    send_assign(j, w);
}

// Fair-share quotas
// Total cores of every worker that isn't DEAD.
static int cluster_cores(void) {
    int total = 0;
    for (int i = 0; worker_at(i); i++)
        if (worker_at(i)->state != WORKER_DEAD) total += worker_at(i)->cores;
    return total;
}

// Cores held right now by this user's RUNNING jobs.
static int user_cores(const char *user) {
    int used = 0;
    for (int id = 1; id <= job_count(); id++) {
        struct job *j = job_get(id);
        if (j->state == JOB_RUNNING && strcmp(j->user, user) == 0) used += j->cores;
    }
    return used;
}

// More than half the cluster's cores. Exactly 50% is fine.
static int over_quota(const char *user, int total) {
    return total > 0 && user_cores(user) * 2 > total;
}

// Should we skip j because its user is over quota? Only if some other user who isn't over quota, has a QUEUED job waiting. Logs each pair once.
static int quota_skip(struct job *j, struct job **order, int n) {
    int total = cluster_cores();
    if (!over_quota(j->user, total)) return 0;

    for (int k = 0; k < n; k++) {
        struct job *o = order[k];
        if (o->state != JOB_QUEUED || strcmp(o->user, j->user) == 0) continue;
        if (over_quota(o->user, total)) continue;
        if (j->quota_logged != o->id) {   // not on every scheduling tick
            log_line("SCHEDULER", "Skipping Job %d (user %s, quota exceeded) in favor of Job %d (user %s)",
                     j->id, j->user, o->id, o->user);
            j->quota_logged = o->id;
        }
        return 1;
    }
    return 0;
}

// Steps 2 and 3: the best worker that fits j, skipping skip_id. *second is the runner-up.
static struct worker *choose(const struct job *j, const char *hash, int skip_id,
                             struct worker **second) {
    struct worker *best = NULL;
    *second = NULL;
    for (int i = 0; worker_at(i); i++) {
        struct worker *w = worker_at(i);
        if (w->id == skip_id || !fits(w, j)) continue;
        if (!best || better(w, best, hash)) { *second = best; best = w; }
        else if (!*second || better(w, *second, hash)) *second = w;
    }
    return best;
}

// Preemption (10)
// Victims first: lowest priority (highest number), then the most recently submitted.
static int victim_order(const void *a, const void *b) {
    const struct job *x = *(struct job *const *)a, *y = *(struct job *const *)b;
    if (x->prio != y->prio) return y->prio - x->prio;
    return y->id - x->id;
}

// Fills v with w's preemptible jobs in victim order and returns how many of
// them (from the front) must die for j to fit. 0 = none suitable / not enough.
static int victims_needed(const struct worker *w, const struct job *j, struct job **v) {
    if (!usable(w, j)) return 0;
    int nv = 0;
    for (int id = 1; id <= job_count(); id++) {
        struct job *r = job_get(id);
        if (r->state == JOB_RUNNING && r->worker_id == w->id && r->preemptible && !r->migrating)
            v[nv++] = r;
    }
    qsort(v, (size_t)nv, sizeof *v, victim_order);

    int cores = w->free_cores, ram = w->free_ram, gpu = w->free_gpu;
    for (int k = 0; k < nv; k++) {
        cores += v[k]->cores; ram += v[k]->ram_mb; gpu += v[k]->gpu;
        if (cores >= j->cores && ram >= j->ram_mb && gpu >= j->gpu) return k + 1;
    }
    return 0;
}

// Step 4 for a priority 1 job: on the worker that needs the fewest kills, kill
// just enough preemptible jobs and start j there. 1 = j started.
static int try_preempt(struct job *j) {
    size_t cap = (size_t)job_count() + 1;
    struct job **v = malloc(cap * sizeof *v), **best_v = malloc(cap * sizeof *v);
    struct worker *best = NULL;
    int need = 0;
    if (!v || !best_v) { free(v); free(best_v); return 0; }

    for (int i = 0; worker_at(i); i++) {
        struct worker *w = worker_at(i);
        int k = victims_needed(w, j, v);
        if (k && (!best || k < need)) {
            best = w;
            need = k;
            memcpy(best_v, v, (size_t)k * sizeof *v);
        }
    }
    if (best) {
        for (int k = 0; k < need; k++) {
            struct job *victim = best_v[k];
            struct msg_kill_job kill = { victim->id, KILL_PREEMPT };
            frame_send(&g_peers[best->peer].c, MSG_KILL_JOB, &kill, sizeof kill);
            log_line("SCHEDULER", "Preempting Job %d (prio %d, user %s) on Worker %d for priority 1 Job %d",
                     victim->id, victim->prio, victim->user, best->id, j->id);
            victim->held_for = j->id;      // not tried again until j has started
            victim->stopping_on = best->id;
            job_requeue(victim);
            send_event_to_user(victim->user,
                               "Job %d was preempted on Worker %d by priority 1 Job %d and moved back to QUEUED.",
                               victim->id, best->id, j->id);
        }
        log_line("SCHEDULER", "Job %d -> Worker %d (preempted %d job%s)",
                 j->id, best->id, need, need == 1 ? "" : "s");
        start_job(j, best);
    }
    free(v);
    free(best_v);
    return best != NULL;
}

static void run_pass(void) {
    pass_now = now_ms();

    // Step 1: the QUEUED jobs, in order.
    int n = 0, total = job_count();
    struct job **order = malloc((size_t)(total ? total : 1) * sizeof *order);
    if (!order) return;
    for (int id = 1; id <= total; id++) {
        struct job *j = job_get(id);
        if (j->state == JOB_QUEUED) order[n++] = j;
    }
    qsort(order, (size_t)n, sizeof *order, compare_jobs);

    for (int k = 0; k < n; k++) {
        struct job *j = order[k];
        if (j->state != JOB_QUEUED) continue;   // started or cancelled earlier this pass

        // Preempted-job hold: wait until the priority 1 job that took its place has
        // started. If that job was cancelled or failed instead, the hold just ends.
        if (j->held_for) {
            const struct job *h = job_get(j->held_for);
            if (h && h->state == JOB_QUEUED) continue;
            j->held_for = 0;
        }

        // User quota: before looking for workers.
        if (quota_skip(j, order, n)) continue;

        const char *hash = job_hash(j);

        // Step 2 - workers that qualify. Step 3 - pick the best, remember the runner-up.
        // A just-migrated job avoids the worker it left, unless only that one qualifies.
        struct worker *second;
        struct worker *best = choose(j, hash, j->migrated_from, &second);
        if (!best && j->migrated_from) best = choose(j, hash, 0, &second);

        // Step 4 is if nobody fits. A priority 1 job tries preemption first;
        // then FIFO stops here and PRIORITY tries the next job.
        if (!best) {
            if (j->prio == 1 && try_preempt(j)) continue;
            if (g_algo == ALGO_FIFO) break;
            continue;
        }
        log_choice(j, best, second, hash);
        start_job(j, best);
    }
    free(order);
}

void sched_maybe_run(void) {
    long t = now_ms();
    if (!requested && t - last_pass_ms < OSN_SCHED_TICK_MS) return;
    requested = 0;
    last_pass_ms = t;
    run_pass();
}