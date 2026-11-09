
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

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
#include <sys/stat.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>
#include <mach/mach_time.h>

#ifdef __APPLE__
#include <libproc.h>
#elif defined(__linux__)
#include <sys/sysinfo.h>
#endif

#define EXEC_MAX_JOBS 128
#define EXEC_PATH_CAP 4096
#define OUTPUT_BUFFER_SIZE 4096
#define TERMINATION_GRACE_SECONDS 2

struct running_job {
    int active;
    int id;
    pid_t pid;

    int kill_requested;
    enum kill_reason kill_reason;

    struct timespec term_time;
    int sigkill_sent;

    int output_fd;
    int log_fd;
    int output_eof;

    int child_exited;
    int wait_status;
    struct timespec exit_time;
    int time_limit_s;
    struct timespec start_time;
    uint64_t rss_kb;
    uint64_t peak_kb;
    uint64_t faults;
    uint64_t cpu_ms;
};

static struct running_job jobs[EXEC_MAX_JOBS];

static void child_exec(const struct job_spec *s, int pipe_write_fd);
static void drain_output(struct running_job *job);
static void finish_job(struct running_job *job);

static out_cb output_callback = NULL;
static done_cb done_callback = NULL;

#ifdef __APPLE__
static void collect_process_stats(struct running_job *job)
{
    struct proc_taskinfo info;

    int result = proc_pidinfo(
        job->pid,
        PROC_PIDTASKINFO,
        0,
        &info,
        sizeof(info)
    );

    if (result != sizeof(info)) {
        return;
    }

    job->rss_kb = info.pti_resident_size / 1024;

    if (job->rss_kb > job->peak_kb) {
        job->peak_kb = job->rss_kb;
    }

    job->faults = info.pti_faults;

    uint64_t total_ticks =
    info.pti_total_user + info.pti_total_system;

    mach_timebase_info_data_t timebase;

    if (mach_timebase_info(&timebase) == KERN_SUCCESS &&
        timebase.denom != 0) {

        job->cpu_ms = (uint64_t)(
            (long double)total_ticks *
            timebase.numer /
            timebase.denom /
            1000000.0L
        );
    }
}
#endif

#ifdef __linux__
static void collect_process_stats(struct running_job *job)
{
    char path[64];
    char line[1024];

    snprintf(path, sizeof(path), "/proc/%d/stat", job->pid);

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        return;
    }

    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return;
    }

    fclose(fp);

    // The process name is inside parentheses and may contain spaces.
    char *end = strrchr(line, ')');
    if (end == NULL) {
        return;
    }

    char *saveptr;
    char *token = strtok_r(end + 2, " ", &saveptr);

    unsigned long long minflt = 0;
    unsigned long long majflt = 0;
    unsigned long long utime = 0;
    unsigned long long stime = 0;
    long long rss_pages = 0;

    for (int field = 3; token != NULL; field++) {
        switch (field) {
            case 10: minflt = strtoull(token, NULL, 10); break;
            case 12: majflt = strtoull(token, NULL, 10); break;
            case 14: utime = strtoull(token, NULL, 10); break;
            case 15: stime = strtoull(token, NULL, 10); break;
            case 24: rss_pages = strtoll(token, NULL, 10); break;
        }

        token = strtok_r(NULL, " ", &saveptr);
    }

    long page_size = sysconf(_SC_PAGESIZE);
    long ticks_per_second = sysconf(_SC_CLK_TCK);

    if (page_size <= 0 || ticks_per_second <= 0) {
        return;
    }

    job->rss_kb = rss_pages > 0
        ? (uint64_t)rss_pages * (uint64_t)page_size / 1024
        : 0;

    if (job->rss_kb > job->peak_kb) {
        job->peak_kb = job->rss_kb;
    }

    job->faults = minflt + majflt;

    job->cpu_ms = (utime + stime) * 1000 / ticks_per_second;
}
#endif




/* Construct the job directory path. */
static int get_job_dir(int id, char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "/tmp/osn_job_%d", id);

    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }

    return 0;
}


/* Create the job and checkpoint directories. */
static int create_job_dirs(int id)
{
    char job_dir[EXEC_PATH_CAP];
    char checkpoint_dir[EXEC_PATH_CAP];

    if (get_job_dir(id, job_dir, sizeof(job_dir)) < 0) {
        return -1;
    }

    int n = snprintf(checkpoint_dir, sizeof(checkpoint_dir),
                     "%s/checkpoint", job_dir);

    if (n < 0 || (size_t)n >= sizeof(checkpoint_dir)) {
        return -1;
    }

    if (mkdir(job_dir, 0700) < 0) {
        if (errno != EEXIST) {
            perror("mkdir job directory");
            return -1;
        }

        struct stat st;

        if (stat(job_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
            fprintf(stderr, "Invalid job directory: %s\n", job_dir);
            return -1;
        }
    }

    if (chmod(job_dir, 0700) < 0) {
        perror("chmod job directory");
        return -1;
    }

    if (mkdir(checkpoint_dir, 0700) < 0 && errno != EEXIST) {
        perror("mkdir checkpoint directory");
        return -1;
    }

    struct stat st;

    if (stat(checkpoint_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "Invalid checkpoint directory\n");
        return -1;
    }

    if (chmod(checkpoint_dir, 0700) < 0) {
        perror("chmod checkpoint directory");
        return -1;
    }

    log_line("EXEC", "Created job directory: %s", job_dir);

    return 0;
}


/* Find a running job using its job ID. */
static struct running_job *find_job(int id)
{
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active && jobs[i].id == id) {
            return &jobs[i];
        }
    }

    return NULL;
}


/* Find an unused slot in the job table. */
static struct running_job *allocate_job(void)
{
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (!jobs[i].active) {
            return &jobs[i];
        }
    }

    return NULL;
}


/* Initialise the execution engine. */
void exec_init(out_cb on_output, done_cb on_done)
{
    memset(jobs, 0, sizeof(jobs));

    output_callback = on_output;
    done_callback = on_done;

    log_line("EXEC", "Execution engine initialized");
}


/*
 * Write all bytes to a file descriptor.
 * write() may write fewer bytes than requested.
 */
static int write_all(int fd, const char *buf, size_t n)
{
    size_t written = 0;

    while (written < n) {
        ssize_t result = write(fd, buf + written, n - written);

        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }

            return -1;
        }

        if (result == 0) {
            return -1;
        }

        written += (size_t)result;
    }

    return 0;
}


/* Start a new job. */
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

    if (create_job_dirs(s->id) < 0) {
        log_line("EXEC", "Could not create directories for job %d", s->id);
        return -1;
    }

    struct running_job *job = allocate_job();

    if (job == NULL) {
        log_line("EXEC", "No free job slots available");
        return -1;
    }

    char job_dir[EXEC_PATH_CAP];
    char output_path[EXEC_PATH_CAP];

    if (get_job_dir(s->id, job_dir, sizeof(job_dir)) < 0) {
        return -1;
    }

    int n = snprintf(output_path, sizeof(output_path),
                     "%s/output.log", job_dir);

    if (n < 0 || (size_t)n >= sizeof(output_path)) {
        return -1;
    }

    /* Open output.log and truncate any previous contents. */
    int log_fd = open(output_path,
                      O_WRONLY | O_CREAT | O_TRUNC,
                      0600);

    if (log_fd < 0) {
        perror("open output.log");
        return -1;
    }

    /* Create pipe for child stdout and stderr. */
    int pipefd[2];

    if (pipe(pipefd) < 0) {
        perror("pipe");
        close(log_fd);
        return -1;
    }

    /* Set the parent read end to nonblocking mode. */
    int flags = fcntl(pipefd[0], F_GETFL);

    if (flags < 0 ||
        fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("fcntl");
        close(pipefd[0]);
        close(pipefd[1]);
        close(log_fd);
        return -1;
    }

    struct timespec start_time;

    if (clock_gettime(CLOCK_MONOTONIC, &start_time) < 0) {
        perror("clock_gettime");
        close(pipefd[0]);
        close(pipefd[1]);
        close(log_fd);
        return -1;
    }

    pid_t pid = fork();

    if (pid < 0) {
        perror("fork");
        close(pipefd[0]);
        close(pipefd[1]);
        close(log_fd);
        return -1;
    }

    if (pid == 0) {
        /* Child process. */
        close(pipefd[0]);
        close(log_fd);

        child_exec(s, pipefd[1]);
        _exit(127);
    }

    /* Parent does not write into the pipe. */
    close(pipefd[1]);

    memset(job, 0, sizeof(*job));

    job->active = 1;
    job->id = s->id;
    job->pid = pid;

    job->kill_requested = 0;
    job->kill_reason = KILL_CANCEL;

    job->output_fd = pipefd[0];
    job->log_fd = log_fd;
    job->output_eof = 0;

    job->child_exited = 0;
    job->wait_status = 0;

    job->time_limit_s = s->time_s;
    job->start_time = start_time;

    log_line("EXEC", "Started job %d with PID %d", s->id, pid);

    return 0;
}


/* Convert a kill reason into readable text. */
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


/*
 * Apply a resource limit without increasing
 * the inherited hard limit.
 */
static int apply_limit(int resource,
                       rlim_t soft_limit,
                       rlim_t hard_limit,
                       const char *name)
{
    struct rlimit old_limit;

    if (getrlimit(resource, &old_limit) < 0) {
        fprintf(stderr, "getrlimit %s failed: %s\n",
                name, strerror(errno));
        return -1;
    }

    if (hard_limit > old_limit.rlim_max) {
        hard_limit = old_limit.rlim_max;
    }

    if (soft_limit > hard_limit) {
        soft_limit = hard_limit;
    }

    struct rlimit new_limit;

    new_limit.rlim_cur = soft_limit;
    new_limit.rlim_max = hard_limit;

    if (setrlimit(resource, &new_limit) < 0) {
        fprintf(stderr, "setrlimit %s failed: %s\n",
                name, strerror(errno));
        return -1;
    }

    fprintf(stderr, "Applied %s limit\n", name);

    return 0;
}


/*
 * Apply CPU, memory and process-count limits
 * before executing the requested program.
 */
static int apply_resource_limits(const struct job_spec *s)
{

    /* 2. Memory limit (MB converted to bytes). */
    if (s->ram_mb > 0) {

#ifdef __APPLE__
        fprintf(stderr,
                "Warning: RLIMIT_AS memory enforcement "
                "is unavailable on this macOS implementation\n");

#elif defined(RLIMIT_AS)

        rlim_t memory_limit =
            (rlim_t)s->ram_mb * 1024 * 1024;

        if (apply_limit(RLIMIT_AS,
                        memory_limit,
                        memory_limit,
                        "memory") < 0) {
            return -1;
        }

#else
        fprintf(stderr,
                "Warning: RLIMIT_AS is unavailable\n");
#endif
    }

    /* 3. Process-count limit. 
#ifdef RLIMIT_NPROC

    if (apply_limit(RLIMIT_NPROC,
                    64,
                    64,
                    "process count") < 0) {
        return -1;
    }

#else
    fprintf(stderr,
            "Warning: RLIMIT_NPROC is unavailable\n");
#endif */

    return 0;
}


/*
 * Execute the requested command inside the child process.
 * Redirect output, set working directory, apply limits,
 * and execute the program.
 */
static void child_exec(const struct job_spec *s, int pipe_write_fd)
{
    /* Redirect stdout and stderr into the output pipe. */
    if (dup2(pipe_write_fd, STDOUT_FILENO) < 0) {
        perror("dup2 stdout");
        _exit(126);
    }

    if (dup2(pipe_write_fd, STDERR_FILENO) < 0) {
        perror("dup2 stderr");
        _exit(126);
    }

    if (pipe_write_fd != STDOUT_FILENO &&
        pipe_write_fd != STDERR_FILENO) {
        close(pipe_write_fd);
    }

    if (s->binary_path != NULL) {
        fprintf(stderr,
                "Binary staging is not implemented yet for job %d\n",
                s->id);
        _exit(126);
    }

    char job_dir[EXEC_PATH_CAP];

    if (get_job_dir(s->id, job_dir, sizeof(job_dir)) < 0) {
        perror("get job directory");
        _exit(126);
    }

    if (chdir(job_dir) < 0) {
        perror("chdir job directory");
        _exit(126);
    }

    /* Apply limits before starting the program. */
    if (apply_resource_limits(s) < 0) {
        fprintf(stderr, "Could not apply resource limits\n");
        _exit(126);
    }

    execvp(s->argv[0], s->argv);

    perror("execvp");
    _exit(127);
}


/*
 * Read available output from the pipe.
 * Save bytes to output.log and invoke the callback.
 */
static void drain_output(struct running_job *job)
{
    if (job == NULL || job->output_fd < 0 || job->output_eof) {
        return;
    }

    char buffer[OUTPUT_BUFFER_SIZE];

    while (1) {
        ssize_t n = read(job->output_fd, buffer, sizeof(buffer));

        if (n > 0) {
            if (job->log_fd >= 0) {
                if (write_all(job->log_fd, buffer, (size_t)n) < 0) {
                    log_line("EXEC", "Could not write job %d output.log: %s",
                             job->id, strerror(errno));

                    close(job->log_fd);
                    job->log_fd = -1;
                }
            }

            if (output_callback != NULL) {
                output_callback(job->id, buffer, (size_t)n);
            }

            continue;
        }

        if (n == 0) {
            job->output_eof = 1;

            close(job->output_fd);
            job->output_fd = -1;

            if (job->log_fd >= 0) {
                close(job->log_fd);
                job->log_fd = -1;
            }

            break;
        }

        if (errno == EINTR) {
            continue;
        }

        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }

        log_line("EXEC", "Read error for job %d: %s",
                 job->id, strerror(errno));

        job->output_eof = 1;

        close(job->output_fd);
        job->output_fd = -1;

        if (job->log_fd >= 0) {
            close(job->log_fd);
            job->log_fd = -1;
        }

        break;
    }
}


/* Finish a job after its output has been drained. */
static void finish_job(struct running_job *job)
{
    if (job == NULL) {
        return;
    }

    int id = job->id;
    int status = job->wait_status;

    int ok = 0;
    int exit_code = -1;
    int signal_number = 0;
    const char *reason = "";

    if (WIFEXITED(status)) {
        exit_code = WEXITSTATUS(status);

        if (exit_code == 0 && !job->kill_requested) {
            ok = 1;
        }
    } else if (WIFSIGNALED(status)) {
        signal_number = WTERMSIG(status);
    }

    if (job->kill_requested) {
        reason = kill_reason_text(job->kill_reason);
    } else if (WIFEXITED(status) && exit_code != 0) {
        reason = "process exited with a non-zero status";
    } else if (WIFSIGNALED(status)) {
        reason = "process terminated by a signal";
    }

    log_line("EXEC",
             "Job %d finished: ok=%d exit=%d signal=%d",
             id, ok, exit_code, signal_number);

    if (job->output_fd >= 0) {
        close(job->output_fd);
    }

    if (job->log_fd >= 0) {
        close(job->log_fd);
    }
    unsigned long peak_kb = (unsigned long)job->peak_kb;

    memset(job, 0, sizeof(*job));

    if (done_callback != NULL) {
        done_callback(id, ok, exit_code, signal_number, peak_kb, reason);
    }
}


/* Check whether any child processes have finished. */
void exec_on_sigchld(void)
{
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
        for (int i = 0; i < EXEC_MAX_JOBS; i++) {
            if (jobs[i].active && jobs[i].pid == pid) {
                jobs[i].child_exited = 1;
                jobs[i].wait_status = status;
                clock_gettime(CLOCK_MONOTONIC, &jobs[i].exit_time);
                break;
            }
        }
    }

    if (pid < 0 && errno != ECHILD && errno != EINTR) {
        log_line("EXEC", "waitpid error: %s", strerror(errno));
    }
}

static int output_tail_expired(struct running_job *job)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);

    long elapsed_ms =
        (now.tv_sec - job->exit_time.tv_sec) * 1000L +
        (now.tv_nsec - job->exit_time.tv_nsec) / 1000000L;

    return elapsed_ms >= 500;
}

static int has_timed_out(const struct running_job *job)
{
    if (job->time_limit_s <= 0) {
        return 0;
    }

    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
        log_line("EXEC", "Could not read monotonic clock: %s",
                 strerror(errno));
        return 0;
    }

    time_t elapsed_seconds = now.tv_sec - job->start_time.tv_sec;
    long elapsed_nanoseconds = now.tv_nsec - job->start_time.tv_nsec;

    if (elapsed_nanoseconds < 0) {
        elapsed_seconds--;
    }

    return elapsed_seconds >= job->time_limit_s;
}

/* Send SIGKILL if the job ignores SIGTERM for too long. */
static void check_termination_escalation(struct running_job *job)
{
    if (job == NULL ||
        !job->active ||
        !job->kill_requested ||
        job->child_exited ||
        job->sigkill_sent) {
        return;
    }

    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
        log_line("EXEC",
                 "Could not check termination deadline for job %d: %s",
                 job->id, strerror(errno));
        return;
    }

    time_t elapsed_seconds = now.tv_sec - job->term_time.tv_sec;
    long elapsed_nanoseconds = now.tv_nsec - job->term_time.tv_nsec;

    if (elapsed_nanoseconds < 0) {
        elapsed_seconds--;
    }

    if (elapsed_seconds < TERMINATION_GRACE_SECONDS) {
        return;
    }

    if (kill(job->pid, SIGKILL) == 0) {
        job->sigkill_sent = 1;

        log_line("EXEC",
                 "Grace period expired; sent SIGKILL to job %d",
                 job->id);
    } else if (errno == ESRCH) {
        /* Process is already gone. Let waitpid collect its status. */
        job->sigkill_sent = 1;
    } else {
        log_line("EXEC",
                 "Could not send SIGKILL to job %d: %s",
                 job->id, strerror(errno));
    }
}

/* Called periodically by the worker. */
void exec_tick(void)
{
    /* Check wall-clock time limits. */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (!jobs[i].active || jobs[i].child_exited) {
            continue;
        }
        
        collect_process_stats(&jobs[i]);

        if (!jobs[i].kill_requested && has_timed_out(&jobs[i])) {
            log_line("EXEC",
                     "Job %d exceeded its %d-second time limit",
                     jobs[i].id,
                     jobs[i].time_limit_s);

            exec_kill(jobs[i].id, KILL_TIMEOUT);
        }
    }

    /* Read available output. */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active) {
            drain_output(&jobs[i]);
        }
    }

    /* Reap completed children first. */
    exec_on_sigchld();

    /* Escalate jobs that have not exited after SIGTERM. */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active) {
            check_termination_escalation(&jobs[i]);
        }
    }

    /* Drain remaining output before reporting completion. */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        struct running_job *job = &jobs[i];

        if (!job->active) {
            continue;
        }

        /* Always collect whatever output is currently available. */
        drain_output(job);

        /*
        * If the main child has exited but the output pipe is
        * still open, allow up to 500 ms for trailing output.
        */
        if (job->child_exited &&
            !job->output_eof &&
            output_tail_expired(job)) {

            /* Final drain before closing the pipe. */
            drain_output(job);

            if (job->output_fd >= 0) {
                close(job->output_fd);
                job->output_fd = -1;
            }

            if (job->log_fd >= 0) {
                close(job->log_fd);
                job->log_fd = -1;
            }

            job->output_eof = 1;
        }

        if (job->child_exited && job->output_eof) {
            finish_job(job);
        }
    }
}


/* Request termination of a particular job. */
void exec_kill(int id, enum kill_reason reason)
{
    struct running_job *job = find_job(id);

    if (job == NULL) {
        log_line("EXEC", "Cannot kill job %d: not running", id);
        return;
    }

    /* Do not overwrite the original termination reason. */
    if (job->kill_requested) {
        return;
    }

    job->kill_requested = 1;
    job->kill_reason = reason;
    job->sigkill_sent = 0;

    /* Record when SIGTERM is sent. */
    if (clock_gettime(CLOCK_MONOTONIC, &job->term_time) < 0) {
        log_line("EXEC",
                 "Could not read clock for job %d: %s",
                 id, strerror(errno));

        /* Without a timestamp, terminate immediately. */
        if (kill(job->pid, SIGKILL) == 0) {
            job->sigkill_sent = 1;
            log_line("EXEC", "Sent SIGKILL to job %d", id);
        } else {
            log_line("EXEC", "Could not send SIGKILL to job %d: %s",
                     id, strerror(errno));
        }

        return;
    }

    if (kill(job->pid, SIGTERM) < 0) {
        if (errno == ESRCH) {
            log_line("EXEC",
                    "Job %d already exited; waiting to reap it",
                    id);
        } else {
            log_line("EXEC",
                    "Could not send SIGTERM to job %d: %s",
                    id, strerror(errno));
        }
    } else {
        log_line("EXEC", "Sent SIGTERM to job %d", id);
    }
}


/* Terminate every running job. */
void exec_kill_all(void)
{
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active) {
            exec_kill(jobs[i].id, KILL_DISCONNECT);
        }
    }
}


/* Return the number of jobs not yet fully completed. */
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
        out[count].rss_kb = jobs[i].rss_kb;
        out[count].peak_kb = jobs[i].peak_kb;
        out[count].faults = jobs[i].faults;
        out[count].cpu_ms = jobs[i].cpu_ms;

        count++;
    }

    return count;
}


/* Return the expected checkpoint directory path. */
const char *exec_checkpoint_dir(int id, char *buf, size_t cap)
{
    if (buf == NULL || cap == 0) {
        return NULL;
    }

    int n = snprintf(buf, cap,
                     "/tmp/osn_job_%d/checkpoint", id);

    if (n < 0 || (size_t)n >= cap) {
        return NULL;
    }

    return buf;
}
