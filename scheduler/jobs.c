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
 
    char *save, *path = strtok_r(copy, " ", &save);
    if (!path) { line_sendf(&p->c, "%s Usage: submit <binary> <flags>", TXT_ERR); return; }
 
    int cores = -1, ram = -1, tm = -1, prio = -1, gpu = 0;
    for (char *flag; (flag = strtok_r(NULL, " ", &save)); ) {
        char *val = strtok_r(NULL, " ", &save);
        int ok;
        if (strcmp(flag, "-cores") == 0) ok = to_int(val, &cores);
        else if (strcmp(flag, "-ram") == 0) ok = to_int(val, &ram);
        else if (strcmp(flag, "-time") == 0) ok = to_int(val, &tm);
        else if (strcmp(flag, "-prio") == 0) ok = to_int(val, &prio);
        else if (strcmp(flag, "-gpu") == 0) ok = to_int(val, &gpu);
        else {
            line_sendf(&p->c, "%s Unknown or unsupported flag %s", TXT_ERR, flag);
            return;
        }
        if (!ok) { line_sendf(&p->c, "%s %s needs a whole number", TXT_ERR, flag); return; }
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
 
    if (jobs_queued() >= OSN_QUEUE_CAPACITY) {
        log_line("SCHEDULER", "Submit by %s rejected: queue full (%d jobs)", p->user, OSN_QUEUE_CAPACITY);
        line_sendf(&p->c, "%s %s", TXT_ERR, TXT_QUEUE_FULL);
        return;
    }
 
    struct job *j = job_new();
    snprintf(j->user, sizeof j->user, "%s", p->user);
    snprintf(j->path, sizeof j->path, "%s", path);
    j->is_file = is_file;
    j->cores = cores; j->ram_mb = ram; j->time_s = tm; j->prio = prio; j->gpu = gpu;
    j->state = JOB_QUEUED;
    j->queued_ms = now_ms();
    j->exit_code = -1;
 
    log_line("SCHEDULER", "Job %d SUBMITTED by %s (%s, %d cores, %dMB, %ds, prio %d, %d GPU)",
             j->id, j->user, j->path, cores, ram, tm, prio, gpu);
    line_sendf(&p->c, "%s %s %d %s", TXT_OK, TXT_SUBMITTED, j->id, job_state_name(j->state));
    sched_request();
}
 
// Keep only the last 64 KB, so "logs" always has something to show.
void job_add_output(struct job *j, const char *data, size_t n) {
    buf_append(&j->log, data, n);
    if (j->log.len > OSN_LOG_BUFFER_BYTES)
        buf_consume(&j->log, j->log.len - OSN_LOG_BUFFER_BYTES);
}
 
void job_finished(int worker_id, const struct msg_job_done *d) {
    struct job *j = job_get(d->job_id);
    if (!j || j->worker_id != worker_id || j->state != JOB_RUNNING) return;
 
    worker_release(worker_id, j);
    j->exit_code = d->exit_code;
    j->signal = d->signal;
    j->peak_kb = (unsigned long)d->peak_kb;
    snprintf(j->reason, sizeof j->reason, "%.*s", (int)sizeof d->reason, d->reason);
 
    if (d->ok) {
        job_set_state(j, JOB_COMPLETED);
        send_event_to_user(j->user, "Job %d COMPLETED successfully.", j->id);
    } else {
        job_set_state(j, JOB_FAILED);
        log_line("SCHEDULER", "Job %d failed on Worker %d: %s", j->id, worker_id, j->reason);
        send_event_to_user(j->user, "Job %d FAILED. Reason: %s.", j->id, j->reason);
    }
    sched_request();   // its cores are free again
}
 
void job_status(int peer, int id) {
    struct conn *c = &g_peers[peer].c;
    struct job *j = job_get(id);
    if (!j) { line_sendf(c, "%s No job with ID %d", TXT_ERR, id); return; }
 
    line_sendf(c, "%s [Job %d] Status: %s", TXT_LINE, j->id, job_state_name(j->state));
    line_sendf(c, "%s [Job %d] User: %s", TXT_LINE, j->id, j->user);
    line_sendf(c, "%s [Job %d] Program: %s", TXT_LINE, j->id, j->path);
    line_sendf(c, "%s [Job %d] Requested: %d cores, %dMB RAM, %ds, prio %d, %d GPU",
               TXT_LINE, j->id, j->cores, j->ram_mb, j->time_s, j->prio, j->gpu);
    if (j->worker_id) line_sendf(c, "%s [Job %d] Assigned to: Worker %d", TXT_LINE, j->id, j->worker_id);
    else line_sendf(c, "%s [Job %d] Assigned to: None", TXT_LINE, j->id);
    if (j->state == JOB_FAILED && j->reason[0])
        line_sendf(c, "%s [Job %d] Reason: %s", TXT_LINE, j->id, j->reason);
    line_sendf(c, "%s", TXT_END);
}