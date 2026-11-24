#include "scheduler.h"
#include "log.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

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

static int fits(const struct worker *w, const struct job *j) {
    return w->state == WORKER_ALIVE && w->peer >= 0 && w->free_cores >= j->cores &&
           w->free_ram >= j->ram_mb && w->free_gpu >= j->gpu;
}

// Step 3 (4D): lower CPU load wins, then fewer jobs, then the older worker.
static int better(const struct worker *a, const struct worker *b) {
    if (a->cpu_load != b->cpu_load) return a->cpu_load < b->cpu_load;
    if (a->njobs != b->njobs) return a->njobs < b->njobs;
    return a->id < b->id;
}

static const char *base_name(const char *path) {
    const char *s = strrchr(path, '/');
    return s ? s + 1 : path;
}

// Send the program file in 64 KB pieces. 0 = sent, -1 = couldn't read it.
static int send_file(struct conn *c, const struct job *j) {
    int fd = open(j->path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) < 0) { close(fd); return -1; }

    struct msg_file_begin fb;
    memset(&fb, 0, sizeof fb);   // sha1 stays empty until caching (section 13)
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
    frame_send(c, MSG_FILE_END, &end, sizeof end);
    return n < 0 ? -1 : 0;
}

static void start_job(struct job *j, struct worker *w) {
    struct conn *c = &g_peers[w->peer].c;

    if (j->is_file && send_file(c, j) < 0) {
        snprintf(j->reason, sizeof j->reason, "Scheduler couldn't read %.150s", j->path);
        job_set_state(j, JOB_FAILED);
        send_event_to_user(j->user, "Job %d FAILED. Reason: %s.", j->id, j->reason);
        job_ended(j);   // cancels anything waiting on it
        return;
    }

    struct msg_assign_job a;
    memset(&a, 0, sizeof a);
    a.job_id = j->id;
    a.cores = (uint32_t)j->cores;
    a.ram_mb = (uint32_t)j->ram_mb;
    a.time_s = (uint32_t)j->time_s;
    a.gpu = (uint32_t)j->gpu;
    a.prio = (uint32_t)j->prio;
    a.flags = j->is_file ? JOBF_HAS_BINARY : 0;
    snprintf(a.name, sizeof a.name, "%s", j->is_file ? base_name(j->path) : j->path);
    frame_send(c, MSG_ASSIGN_JOB, &a, sizeof a);

    worker_reserve(w->id, j);
    j->worker_id = w->id;
    j->attempts++;
    job_set_state(j, JOB_RUNNING);
        if (j->attempts > 1)   
        send_event_to_user(j->user, "Job %d (attempt %d) RUNNING on Worker %d.", j->id, j->attempts, w->id);
    else
        send_event_to_user(j->user, "Job %d RUNNING on Worker %d.", j->id, w->id);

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

        // Step 2: workers that qualify. Step 3: pick the best, remember the runner-up.
        struct worker *best = NULL, *second = NULL;
        for (int i = 0; worker_at(i); i++) {
            struct worker *w = worker_at(i);
            if (!fits(w, j)) continue;
            if (!best || better(w, best)) { second = best; best = w; }
            else if (!second || better(w, second)) second = w;
        }

        // Step 4: nobody fits. FIFO stops here; PRIORITY tries the next job.
        if (!best) {
            if (g_algo == ALGO_FIFO) break;
            continue;
        }

        if (second && best->cpu_load != second->cpu_load)
            log_line("SCHEDULER", "Job %d -> Worker %d (chosen over %d: CPU %u%% vs %u%%)",
                     j->id, best->id, second->id, best->cpu_load, second->cpu_load);
        else if (second)
            log_line("SCHEDULER", "Job %d -> Worker %d (chosen over %d: same CPU %u%%, %d vs %d jobs)",
                     j->id, best->id, second->id, best->cpu_load, best->njobs, second->njobs);
        else
            log_line("SCHEDULER", "Job %d -> Worker %d (only worker with enough free resources)",
                     j->id, best->id);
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