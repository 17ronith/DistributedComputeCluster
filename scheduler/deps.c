#include "scheduler.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void add_dep(int **deps, int *n, int id) {
    for (int k = 0; k < *n; k++)
        if ((*deps)[k] == id) return;   // already in the list
    int *p = realloc(*deps, (size_t)(*n + 1) * sizeof **deps);
    if (!p) { perror("realloc"); abort(); }
    *deps = p;
    (*deps)[(*n)++] = id;
}

// "1,g3,5" -> job IDs, with g3 meaning every job in group 3 right now.
// Returns how many, or -1 with a reason in err.
int deps_parse(const char *list, int **out, char *err, size_t errlen) {
    char copy[OSN_MAX_LINE];
    snprintf(copy, sizeof copy, "%s", list);
    int *deps = NULL, n = 0;

    char *save;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        int group = (tok[0] == 'g');
        char *num = group ? tok + 1 : tok, *end;
        long v = strtol(num, &end, 10);
        if (*num == '\0' || *end != '\0' || v < 1) {
            snprintf(err, errlen, "Bad dependency '%s'", tok);
            free(deps);
            return -1;
        }

        if (!group) {
            if (!job_get((int)v)) {
                snprintf(err, errlen, "Job %ld doesn't exist", v);
                free(deps);
                return -1;
            }
            add_dep(&deps, &n, (int)v);
            continue;
        }

        // A group: whoever is in it at this moment. Later members don't count.
        int found = 0;
        for (int id = 1; id <= job_count(); id++)
            if (job_get(id)->group == v) { add_dep(&deps, &n, id); found = 1; }
        if (!found) {
            snprintf(err, errlen, "Group %ld doesn't exist", v);
            free(deps);
            return -1;
        }
    }
    if (n == 0) { snprintf(err, errlen, "-depends-on needs at least one job"); return -1; }
    *out = deps;
    return n;
}

// 1 = all dependencies COMPLETED, 0 = still waiting,
// -1 = one failed or was cancelled (*culprit is that job).
static int check(const struct job *j, const struct job **culprit) {
    int done = 1;
    for (int k = 0; k < j->ndeps; k++) {
        const struct job *d = job_get(j->deps[k]);
        if (d->state == JOB_COMPLETED) continue;
        if (job_is_over(d)) { *culprit = d; return -1; }
        done = 0;
    }
    return done;
}

static void promote(struct job *j) {
    log_line("SCHEDULER", "Job %d WAITING -> QUEUED (dependency satisfied)", j->id);
    j->state = JOB_QUEUED;
    j->queued_ms = now_ms();
    send_event_to_user(j->user, "Job %d moved from WAITING to QUEUED (dependency satisfied).", j->id);
    sched_request();
}

static void cancel_waiting(struct job *j, const struct job *culprit) {
    log_line("SCHEDULER", "Job %d WAITING -> CANCELLED (dependency Job %d %s)",
             j->id, culprit->id, job_state_name(culprit->state));
    j->state = JOB_CANCELLED;
    snprintf(j->reason, sizeof j->reason, "Dependency Job %d %s",
             culprit->id, job_state_name(culprit->state));
    send_event_to_user(j->user, "Job %d WAITING -> CANCELLED (dependency Job %d %s).",
                       j->id, culprit->id, job_state_name(culprit->state));
    job_ended(j);   // cascades to anything waiting on this job
}

// Right after submit: its dependencies may already be finished.
void deps_after_submit(struct job *j) {
    const struct job *culprit = NULL;
    int r = check(j, &culprit);
    if (r == 1) promote(j);
    else if (r == -1) cancel_waiting(j, culprit);
}

// A job just ended: wake up or cancel everything waiting on it.
void deps_job_over(const struct job *done) {
    for (int id = 1; id <= job_count(); id++) {
        struct job *w = job_get(id);
        if (w->state != JOB_WAITING) continue;
        int waits_on_it = 0;
        for (int k = 0; k < w->ndeps; k++) waits_on_it |= (w->deps[k] == done->id);
        if (!waits_on_it) continue;

        const struct job *culprit = NULL;
        int r = check(w, &culprit);
        if (r == 1) promote(w);
        else if (r == -1) cancel_waiting(w, culprit);
    }
}