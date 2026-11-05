
#define _POSIX_C_SOURCE 200809L

#include "exec.h"
#include "../common/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>

#define EXEC_MAX_JOBS 128

struct running_job {
    int active;
    int id;
    pid_t pid;

    int kill_requested;
    enum kill_reason kill_reason;
};

static struct running_job jobs[EXEC_MAX_JOBS];

static out_cb output_callback = NULL;
static done_cb done_callback = NULL;


// Find a running job using its job ID.
static struct running_job *find_job(int id)
{
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active && jobs[i].id == id) {
            return &jobs[i];
        }
    }

    return NULL;
}


// Find an unused slot in our job table.
static struct running_job *allocate_job(void)
{
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (!jobs[i].active) {
            return &jobs[i];
        }
    }

    return NULL;
}

// Initialise the execution engine.
void exec_init(out_cb on_output, done_cb on_done)
{
    memset(jobs, 0, sizeof(jobs));

    output_callback = on_output;
    done_callback = on_done;

    log_line("EXEC", "Execution engine initialized");
}

// Start a new job.
int exec_start(const struct job_spec *s)
{
    if (s == NULL || s->argv[0] == NULL) {
        log_line("EXEC", "Invalid job specification");
        return -1;
    }

    if (find_job(s->id) != NULL) {
        log_line("EXEC", "Job %d is already running", s->id);
        return -1;
    }

    struct running_job *slot = allocate_job();

    if (slot == NULL) {
        log_line("EXEC", "No free job slots available");
        return -1;
    }

    log_line("EXEC", "Starting job %d: %s",
             s->id, s->argv[0]);

    pid_t pid = fork();

    if (pid < 0) {
        log_line("EXEC", "fork failed for job %d: %s",
                 s->id, strerror(errno));
        return -1;
    }

    if (pid == 0) {
        // Child process.
        child_exec(s);
    }

    // Parent process stores the child's information.
    memset(slot, 0, sizeof(*slot));

    slot->active = 1;
    slot->id = s->id;
    slot->pid = pid;

    log_line("EXEC", "Job %d started with PID %ld",
             s->id, (long)pid);

    return 0;
}