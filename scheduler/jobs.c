#include "scheduler.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Job N lives at jobs[N - 1]. Jobs are never deleted, so IDs stay valid.
static struct job **jobs;
static int njobs, cap;

struct job *job_get(int id) {
    return (id >= 1 && id <= njobs) ? jobs[id - 1] : NULL;
}

int job_count(void) { return njobs; }

int jobs_queued(void) {
    int n = 0;
    for (int k = 0; k < njobs; k++) n += (jobs[k]->state == JOB_QUEUED);
    return n;
}

int job_is_over(const struct job *j) {
    return j->state == JOB_COMPLETED || j->state == JOB_FAILED ||
           j->state == JOB_CANCELLED || j->state == JOB_FAILED_PERMANENT;
}

static struct job *job_new(void) {
    if (njobs == cap) {
        cap = cap ? cap * 2 : 64;
        jobs = realloc(jobs, (size_t)cap * sizeof *jobs);
        if (!jobs) { perror("realloc"); abort(); }
    }
    struct job *j = calloc(1, sizeof *j);
    if (!j) { perror("calloc"); abort(); }
    j->id = ++njobs;
    jobs[njobs - 1] = j;
    return j;
}

void job_set_state(struct job *j, enum job_state s) {
    log_line("SCHEDULER", "Job %d %s -> %s", j->id, job_state_name(j->state), job_state_name(s));
    j->state = s;
    if (s == JOB_QUEUED) j->queued_ms = now_ms();
}

// Reads a whole number from s into *out. 0 if it isn't one.
static int to_int(const char *s, int *out) {
    if (!s) return 0;
    char *end;
    long v = strtol(s, &end, 10);
    if (*s == '\0' || *end != '\0') return 0;
    *out = (int)v;
    return 1;
}

// SUBMIT <binary> -cores N -ram MB -time S -prio P [-gpu N]
void job_submit(int peer, const char *args) {
    struct peer *p = &g_peers[peer];
    char copy[OSN_MAX_LINE];
    snprintf(copy, sizeof copy, "%s", args);

    // The path runs up to the first flag, so it may contain spaces: the client
    // sends an absolute path, and folders like "Course Project" are common.
    char *flags = strstr(copy, " -"), none[1] = "";
    if (flags) *flags++ = '\0';
    else flags = none;
    char *path = copy, *save;
    while (*path == ' ') path++;
    if (!*path) { line_sendf(&p->c, "%s Usage: submit <binary> <flags>", TXT_ERR); return; }

    int cores = -1, ram = -1, tm = -1, prio = -1, gpu = 0, group = 0, every = 0, preemptible = 0;
    const char *deps_list = NULL;
    for (char *flag = strtok_r(flags, " ", &save); flag; flag = strtok_r(NULL, " ", &save)) {
        if (strcmp(flag, "-preemptible") == 0) { preemptible = 1; continue; }   // takes no value
        char *val = strtok_r(NULL, " ", &save);
        int ok;
        if (strcmp(flag, "-depends-on") == 0) {
            if (!val) { line_sendf(&p->c, "%s -depends-on needs a list like 1,2,g3", TXT_ERR); return; }
            deps_list = val;
            continue;
        }
        if (strcmp(flag, "-cores") == 0) ok = to_int(val, &cores);
        else if (strcmp(flag, "-ram") == 0) ok = to_int(val, &ram);
        else if (strcmp(flag, "-time") == 0) ok = to_int(val, &tm);
        else if (strcmp(flag, "-prio") == 0) ok = to_int(val, &prio);
        else if (strcmp(flag, "-gpu") == 0) ok = to_int(val, &gpu);
        else if (strcmp(flag, "-group") == 0) ok = to_int(val, &group) && group >= 1;
        else if (strcmp(flag, "-every") == 0) ok = to_int(val, &every) && every >= 1;
        else {
            line_sendf(&p->c, "%s Unknown or unsupported flag %s", TXT_ERR, flag);
            return;
        }
        if (!ok) { line_sendf(&p->c, "%s %s needs a positive whole number", TXT_ERR, flag); return; }
    }

    if (cores < 1 || ram < 1 || tm < 1 || prio < 1) {
        line_sendf(&p->c, "%s -cores, -ram, -time and -prio are required and must be positive", TXT_ERR);
        return;
    }
    if (prio > 3) { line_sendf(&p->c, "%s -prio must be 1, 2 or 3", TXT_ERR); return; }
    if (gpu < 0) { line_sendf(&p->c, "%s -gpu can't be negative", TXT_ERR); return; }

    // A path with a slash is a file we send to the worker; "ls" is just run by name.
    int is_file = strchr(path, '/') != NULL;
    if (is_file && access(path, R_OK) != 0) {
        line_sendf(&p->c, "%s Scheduler can't read %s", TXT_ERR, path);
        return;
    }
    if (strlen(path) >= OSN_MAX_NAME) { line_sendf(&p->c, "%s Path too long", TXT_ERR); return; }
    if (every && deps_list) {
        line_sendf(&p->c, "%s -every can't be combined with -depends-on", TXT_ERR);
        return;
    }

    // Everything the job (or every job a cron template spawns) is made from.
    struct job tmpl;
    memset(&tmpl, 0, sizeof tmpl);
    snprintf(tmpl.user, sizeof tmpl.user, "%s", p->user);
    snprintf(tmpl.path, sizeof tmpl.path, "%s", path);
    tmpl.is_file = is_file;
    tmpl.cores = cores; tmpl.ram_mb = ram; tmpl.time_s = tm; tmpl.prio = prio; tmpl.gpu = gpu;
    tmpl.group = group;
    tmpl.preemptible = preemptible;

    // -every registers a template instead of a job; copies check the queue cap.
    if (every) { cron_add(peer, &tmpl, every); return; }

    if (jobs_queued() >= OSN_QUEUE_CAPACITY) {
        log_line("SCHEDULER", "Submit by %s rejected: queue full (%d jobs)", p->user, OSN_QUEUE_CAPACITY);
        line_sendf(&p->c, "%s %s", TXT_ERR, TXT_QUEUE_FULL);
        return;
    }

    // Dependencies must point at jobs or groups that exist right now 
    int *deps = NULL, ndeps = 0;
    if (deps_list) {
        char err[128];
        ndeps = deps_parse(deps_list, &deps, err, sizeof err);
        if (ndeps < 0) { line_sendf(&p->c, "%s %s", TXT_ERR, err); return; }
    }

    tmpl.deps = deps;
    tmpl.ndeps = ndeps;
    struct job *j = job_spawn(&tmpl);

    if (ndeps) {
        // "OK SUBMITTED 7 WAITING 1,2,5"
        char ids[OSN_MAX_LINE] = "";
        size_t len = 0;
        for (int k = 0; k < ndeps && len < sizeof ids - 16; k++)
            len += (size_t)snprintf(ids + len, sizeof ids - len, "%s%d", k ? "," : "", deps[k]);
        line_sendf(&p->c, "%s %s %d %s %s", TXT_OK, TXT_SUBMITTED, j->id, job_state_name(JOB_WAITING), ids);
        deps_after_submit(j);   // they may all be finished already
    } else {
        line_sendf(&p->c, "%s %s %d %s", TXT_OK, TXT_SUBMITTED, j->id, job_state_name(j->state));
    }
}

// A new job with tmpl's command, resources and user. Used by submit and cron.
struct job *job_spawn(const struct job *tmpl) {
    struct job *j = job_new();
    int id = j->id;
    *j = *tmpl;   // tmpl's buffers are empty, so nothing is shared
    j->id = id;
    j->state = j->ndeps ? JOB_WAITING : JOB_QUEUED;
    j->queued_ms = now_ms();
    j->exit_code = -1;

    log_line("SCHEDULER", "Job %d SUBMITTED by %s (%s, %d cores, %dMB, %ds, prio %d, %d GPU%s) -> %s",
             j->id, j->user, j->path, j->cores, j->ram_mb, j->time_s, j->prio, j->gpu,
             j->preemptible ? ", preemptible" : "", job_state_name(j->state));
    sched_request();
    return j;
}

// Back to QUEUED without using up an attempt: preemption (10) and migration (14)
// aren't faults. Aging restarts from now.
void job_requeue(struct job *j) {
    worker_release(j->worker_id, j);
    j->worker_id = 0;
    if (j->attempts > 0) j->attempts--;
    j->rss_kb = j->faults = j->cpu_ms = 0;
    job_set_state(j, JOB_QUEUED);
    sched_request();
}

// Every final state goes through here: end log follows, then wake or
// cancel whatever was waiting on this job
void job_ended(struct job *j) {
    buf_free(&j->ckpt);   // it will never run again
    logs_job_over(j);
    deps_job_over(j);
}

// Keep only the last 64 KB, so "logs" always has something to show,
// and pass new output straight on to anyone following
void job_add_output(struct job *j, const char *data, size_t n) {
    buf_append(&j->log, data, n);
    if (j->log.len > OSN_LOG_BUFFER_BYTES)
        buf_consume(&j->log, j->log.len - OSN_LOG_BUFFER_BYTES);
    logs_new_output(j, data, n);
}

void job_finished(int worker_id, const struct msg_job_done *d) {
    struct job *j = job_get(d->job_id);
    if (!j) return;
    if (j->stopping_on == worker_id) {   // a preempted copy is gone: that worker is fine again
        j->stopping_on = 0;
        sched_request();
    }
    if (j->worker_id != worker_id || j->state != JOB_RUNNING) return;
    if (j->migrating && !d->ok && migrate_done(j)) return;   // stopped on purpose (14)

    worker_release(worker_id, j);
    j->exit_code = d->exit_code;
    j->signal = d->signal;
    if (d->peak_kb) j->peak_kb = (unsigned long)d->peak_kb;
    snprintf(j->reason, sizeof j->reason, "%.*s", (int)sizeof d->reason, d->reason);

    if (d->ok) {
        job_set_state(j, JOB_COMPLETED);
        send_event_to_user(j->user, "Job %d COMPLETED successfully.", j->id);
    } else {
        job_set_state(j, JOB_FAILED);
        log_line("SCHEDULER", "Job %d failed on Worker %d: %s", j->id, worker_id, j->reason);
        send_event_to_user(j->user, "Job %d FAILED. Reason: %s.", j->id, j->reason);
    }
    job_ended(j);
    sched_request();   // its cores are free again
}

// Its worker died (4C). Try again elsewhere, unless it has used up its attempts.
void job_rescue(struct job *j) {
    j->worker_id = 0;
    j->migrating = 0;   // the worker died mid-migration: this is a normal rescue now
    j->rss_kb = j->faults = j->cpu_ms = 0;

    if (j->attempts >= OSN_RETRY_LIMIT) {
        log_line("SCHEDULER", "Job %d RUNNING -> LOST -> FAILED_PERMANENT (%d attempts used)",
                 j->id, j->attempts);
        j->state = JOB_FAILED_PERMANENT;
        snprintf(j->reason, sizeof j->reason, "Its worker died on all %d attempts", j->attempts);
        send_event_to_user(j->user, "Job %d FAILED_PERMANENT: its worker died on all %d attempts.",
                           j->id, j->attempts);
        job_ended(j);
        return;
    }
    log_line("SCHEDULER", "Job %d RUNNING -> LOST -> QUEUED", j->id);
    j->state = JOB_QUEUED;
    j->queued_ms = now_ms();
    send_event_to_user(j->user, "Job %d (attempt %d) moved back to QUEUED.", j->id, j->attempts);
}

// CANCEL <job_id> Only the job's owner may cancel it.
void job_cancel(int peer, int id) {
    struct peer *p = &g_peers[peer];
    struct job *j = job_get(id);
    if (!j) { line_sendf(&p->c, "%s No job with ID %d", TXT_ERR, id); return; }
    if (strcmp(j->user, p->user) != 0) {
        line_sendf(&p->c, "%s Job %d belongs to %s", TXT_ERR, id, j->user);
        return;
    }
    if (job_is_over(j)) {
        line_sendf(&p->c, "%s Job %d is already %s", TXT_ERR, id, job_state_name(j->state));
        return;
    }

    enum job_state old = j->state;
    if (old == JOB_RUNNING) {
        // Tell the worker to kill it. Its resources come back now, not when
        // the worker confirms, so a slow or dead worker can't hold them.
        struct worker *w = worker_get(j->worker_id);
        if (w && w->peer >= 0) {
            struct msg_kill_job k = { j->id, KILL_CANCEL };
            frame_send(&g_peers[w->peer].c, MSG_KILL_JOB, &k, sizeof k);
        }
        worker_release(j->worker_id, j);
        log_line("SCHEDULER", "Job %d RUNNING -> CANCELLED (kill sent, requested by %s)", j->id, p->user);
    } else {
        log_line("SCHEDULER", "Job %d %s -> CANCELLED (requested by %s)",
                 j->id, job_state_name(old), p->user);
    }
    j->state = JOB_CANCELLED;
    snprintf(j->reason, sizeof j->reason, "Cancelled by %s", p->user);

    line_sendf(&p->c, "%s Job %d cancelled", TXT_OK, j->id);
    send_event_to_user(j->user, "Job %d %s -> CANCELLED (requested by %s).",
                       j->id, job_state_name(old), p->user);
    job_ended(j);
    sched_request();
}

// STATUS <job_id>, laid out like the spec's example in 5D.
void job_status(int peer, int id) {
    struct conn *c = &g_peers[peer].c;
    struct job *j = job_get(id);
    if (!j) { line_sendf(c, "%s No job with ID %d", TXT_ERR, id); return; }

    line_sendf(c, "%s Job %d [%s]", TXT_LINE, j->id, job_state_name(j->state));
    line_sendf(c, "%s - User: %s", TXT_LINE, j->user);
    line_sendf(c, "%s - Program: %s", TXT_LINE, j->path);
    if (j->state == JOB_RUNNING) {
        line_sendf(c, "%s - Current RAM: %luMB / %dMB Limit", TXT_LINE, j->rss_kb / 1024, j->ram_mb);
        line_sendf(c, "%s - Page Faults: %lu", TXT_LINE, j->faults);
        line_sendf(c, "%s - CPU Time: %.1fs", TXT_LINE, j->cpu_ms / 1000.0);
    } else if (job_is_over(j) && j->peak_kb) {
        line_sendf(c, "%s - Peak RAM: %luMB / %dMB Limit", TXT_LINE, j->peak_kb / 1024, j->ram_mb);
    }
    if (j->attempts > 1) line_sendf(c, "%s - Attempts: %d", TXT_LINE, j->attempts);
    if (j->reason[0]) line_sendf(c, "%s - Reason: %s", TXT_LINE, j->reason);
    if (j->group) line_sendf(c, "%s - Group: %d", TXT_LINE, j->group);
    if (j->preemptible) line_sendf(c, "%s - Preemptible: yes", TXT_LINE);
    if (j->cron_id) line_sendf(c, "%s - Spawned by: Cron %d", TXT_LINE, j->cron_id);
    ckpt_status(c, j);

    // For WAITING jobs: which dependencies are still unfinished
    if (j->state == JOB_WAITING) {
        char ids[OSN_MAX_LINE] = "";
        size_t len = 0;
        for (int k = 0; k < j->ndeps && len < sizeof ids - 16; k++)
            if (job_get(j->deps[k])->state != JOB_COMPLETED)
                len += (size_t)snprintf(ids + len, sizeof ids - len, "%sJob %d", len ? ", " : "", j->deps[k]);
        line_sendf(c, "%s - Waiting on: %s", TXT_LINE, ids);
    }

    if (j->state == JOB_RUNNING) line_sendf(c, "%s [Job %d] Assigned to: Worker %d", TXT_LINE, j->id, j->worker_id);
    else line_sendf(c, "%s [Job %d] Assigned to: None", TXT_LINE, j->id);
    line_sendf(c, "%s", TXT_END);
}