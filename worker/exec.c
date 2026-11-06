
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
static void child_exec(const struct job_spec *s);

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



// Convert a kill reason into readable text.
static const char *kill_reason_text(enum kill_reason reason)
{
    switch (reason) {
        case KILL_CANCEL:     return "cancelled";
        case KILL_PREEMPT:    return "preempted";
        case KILL_MIGRATE:    return "migration requested";
        case KILL_TIMEOUT:    return "time limit exceeded";
        case KILL_OOM:        return "out of memory";
        case KILL_DISCONNECT: return "scheduler disconnected";
    }

    return "unknown kill reason";
}




// Execute the requested command inside the child process.
static void child_exec(const struct job_spec *s)
{
    if (s->binary_path != NULL) {
        fprintf(stderr,
                "Binary staging is not implemented yet for job %d\n",
                s->id);
        _exit(126);
    }

    execvp(s->argv[0], s->argv);

    // execvp only returns when execution fails.
    perror("execvp");
    _exit(127);
}





// Handle a completed child process.
static void finish_job(pid_t pid, int status)
{
    struct running_job *job = NULL;

    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active && jobs[i].pid == pid) {
            job = &jobs[i];
            break;
        }
    }

    if (job == NULL) {
        return;
    }

    int id = job->id;
    int ok = 0;
    int exit_code = -1;
    int signal_number = 0;
    const char *reason = "";

    if (job->kill_requested) {
        reason = kill_reason_text(job->kill_reason);
    } else if (WIFEXITED(status)) {
        exit_code = WEXITSTATUS(status);

        if (exit_code == 0) {
            ok = 1;
        } else {
            reason = "process exited with a non-zero status";
        }
    } else if (WIFSIGNALED(status)) {
        signal_number = WTERMSIG(status);
        reason = "process terminated by a signal";
    }

    log_line("EXEC",
             "Job %d finished: ok=%d exit=%d signal=%d",
             id, ok, exit_code, signal_number);

    // Free the slot before calling the callback.
    memset(job, 0, sizeof(*job));

    if (done_callback != NULL) {
        done_callback(id, ok, exit_code, signal_number, 0, reason);
    }
}


// Check whether any child processes have finished.
void exec_on_sigchld(void)
{
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        finish_job(pid, status);
    }

    if (pid < 0 && errno != ECHILD && errno != EINTR) {
        log_line("EXEC", "waitpid error: %s", strerror(errno));
    }
}


// Called periodically by the worker.
void exec_tick(void)
{
    // Output polling and time-limit checks will be added
    // in the upcoming implementation stages.

    exec_on_sigchld();
}


// Request termination of a particular job.
void exec_kill(int id, enum kill_reason reason)
{
    struct running_job *job = find_job(id);

    if (job == NULL) {
        log_line("EXEC", "Cannot kill job %d: not running", id);
        return;
    }

    job->kill_requested = 1;
    job->kill_reason = reason;

    if (kill(job->pid, SIGTERM) < 0) {
        log_line("EXEC", "Could not terminate job %d: %s",
                 id, strerror(errno));
    } else {
        log_line("EXEC", "Sent SIGTERM to job %d", id);
    }
}


// Terminate every running job.
void exec_kill_all(void)
{
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active) {
            exec_kill(jobs[i].id, KILL_DISCONNECT);
        }
    }
}


// Return the number of currently running jobs.
int exec_active_count(void)
{
    int count = 0;

    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active) {
            count++;
        }
    }

    return count;
}


// Temporary telemetry implementation.
// Actual resource measurements will be implemented later.
int exec_telemetry(struct job_telem *out, int max)
{
    if (out == NULL || max <= 0) {
        return 0;
    }

    int count = 0;

    for (int i = 0; i < EXEC_MAX_JOBS && count < max; i++) {
        if (!jobs[i].active) {
            continue;
        }

        out[count].job_id = jobs[i].id;
        out[count].rss_kb = 0;
        out[count].peak_kb = 0;
        out[count].faults = 0;
        out[count].cpu_ms = 0;

        count++;
    }

    return count;
}


// Return the expected checkpoint directory path.
const char *exec_checkpoint_dir(int id, char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) {
        return NULL;
    }

    // Construct the path using the shared project convention.
    int n = snprintf(buf, cap, "/tmp/osn_job_%d/checkpoint", id);

    if (n < 0 || (size_t)n >= cap) {
        return NULL;
    }

    return buf;
}
