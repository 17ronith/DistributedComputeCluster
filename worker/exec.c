#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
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
#include <sys/resource.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <limits.h>
#include <time.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

#include "jobsetup.h"
#include "monitor.h"
#include "diag.h"

#define EXEC_MAX_JOBS 128
#define EXEC_PATH_CAP 4096
#define OUTPUT_BUFFER_SIZE 4096
#define TERMINATION_GRACE_SECONDS OSN_MIGRATE_GRACE_S

struct running_job {
    int active;
    int id;
    pid_t pid;

    int kill_requested;
    enum kill_reason kill_reason;

    struct timespec term_time;
    int sigkill_sent;
    int group_kill_sent;

    int log_fd;                 /* read end of output.log */
    off_t output_offset;        /* next byte to forward to the scheduler */
    int output_eof;

    int child_exited;
    int wait_status;
    struct timespec exit_time;
    int time_limit_s;
    int ram_mb;
    struct timespec start_time;
    uint64_t rss_kb;
    uint64_t peak_kb;
    uint64_t faults;
    uint64_t cpu_ms;
};

static struct running_job jobs[EXEC_MAX_JOBS];

static void drain_output(struct running_job *job);
static void finish_job(struct running_job *job);

static out_cb output_callback = NULL;
static done_cb done_callback = NULL;

/* Sample resource usage through the platform-specific monitor module. */
static void collect_process_stats(struct running_job *job)
{
    struct monitor_sample sample;
    if (monitor_sample(job->pid, &sample) == 0) {
        job->rss_kb = sample.rss_kb;
        if (job->rss_kb > job->peak_kb)
            job->peak_kb = job->rss_kb;
        job->faults = sample.faults;
        job->cpu_ms = sample.cpu_ms;
    }
}

/*
 * A short-lived process may exit before the first live /proc or proc_pidinfo
 * sample.  wait4() supplies final cumulative usage, including max RSS, so a
 * completed job still reports useful peak-memory, fault, and CPU telemetry.
 */
static void collect_wait_usage(struct running_job *job, const struct rusage *usage)
{
    if (job == NULL || usage == NULL)
        return;

    if (usage->ru_maxrss > 0) {
#ifdef __APPLE__
        /* Darwin reports ru_maxrss in bytes; Linux reports it in KiB. */
        uint64_t peak_kb = (uint64_t)usage->ru_maxrss / 1024U;
#else
        uint64_t peak_kb = (uint64_t)usage->ru_maxrss;
#endif
        if (peak_kb > job->peak_kb)
            job->peak_kb = peak_kb;
    }

    if (usage->ru_minflt >= 0 && usage->ru_majflt >= 0)
        job->faults = (uint64_t)usage->ru_minflt + (uint64_t)usage->ru_majflt;

    uint64_t user_ms = (uint64_t)usage->ru_utime.tv_sec * 1000U +
                       (uint64_t)usage->ru_utime.tv_usec / 1000U;
    uint64_t system_ms = (uint64_t)usage->ru_stime.tv_sec * 1000U +
                         (uint64_t)usage->ru_stime.tv_usec / 1000U;
    if (user_ms + system_ms > job->cpu_ms)
        job->cpu_ms = user_ms + system_ms;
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

    jobsetup_init();

    log_line("WORKER", "Execution engine initialized");
}


/*
 * The worker's scheduler socket and other internal descriptors must never be
 * inherited by an untrusted job.  stdout/stderr are already redirected to
 * the job's output.log when this is called.
 */
static void close_child_fds(void)
{
#if defined(__linux__) && defined(SYS_close_range)
    if (syscall(SYS_close_range, (unsigned int)(STDERR_FILENO + 1),
                UINT_MAX, 0U) == 0)
        return;
#endif

    struct rlimit limit;
    rlim_t max_fd = 65536;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_cur != RLIM_INFINITY)
        max_fd = limit.rlim_cur;
    if (max_fd > (rlim_t)INT_MAX)
        max_fd = (rlim_t)INT_MAX;
    for (int fd = STDERR_FILENO + 1; (rlim_t)fd < max_fd; fd++)
        (void)close(fd);
}

static int process_group_exists(pid_t pgid)
{
    if (pgid <= 0)
        return 0;
    if (kill(-pgid, 0) == 0)
        return 1;
    return errno == EPERM;
}

static int signal_process_group(pid_t pgid, int signal_number)
{
    if (pgid <= 0) {
        errno = EINVAL;
        return -1;
    }
    /* Every child establishes pgid == pid before setup or exec. */
    return kill(-pgid, signal_number);
}

/* Report failures that happen before a child process exists. */
static int report_start_failure(int id, const char *message)
{
    log_line("WORKER", "Could not start job %d: %s", id, message);
    jobsetup_cleanup(id);
    if (done_callback != NULL)
        done_callback(id, 0, -1, 0, 0, message);
    return -1;
}

/*
 * Put a checkpoint saved on another worker into checkpoint/state before the
 * job starts, so it resumes instead of starting over (section 14). The child
 * chowns the whole job tree, so the job can read and replace it.
 */
static int restore_checkpoint(int id, const char *data, size_t len)
{
    char path[EXEC_PATH_CAP];
    int n = snprintf(path, sizeof(path), OSN_JOB_DIR_FMT "/%s/%s",
                     id, OSN_CHECKPOINT_SUBDIR, OSN_CHECKPOINT_FILE);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    int flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    int fd = open(path, flags, 0600);
    if (fd < 0)
        return -1;
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, data + done, len - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            int saved = errno;
            close(fd);
            unlink(path);
            errno = saved;
            return -1;
        }
        done += (size_t)w;
    }
    if (close(fd) < 0)
        return -1;
    log_line("WORKER", "Restored checkpoint for job %d (%zu bytes)", id, len);
    return 0;
}

/* Start a new job. */
int exec_start(const struct job_spec *s)
{
    if (s == NULL || s->id <= 0) {
        log_line("WORKER", "Invalid job specification (missing or invalid job ID)");
        errno = EINVAL;
        return -1;
    }

    if (find_job(s->id) != NULL) {
        log_line("WORKER", "Job %d is already running", s->id);
        errno = EEXIST;
        return -1;
    }

    if (s->argv[0] == NULL || s->argv[0][0] == '\0' ||
        s->time_s < 0 || s->ram_mb < 0) {
        errno = EINVAL;
        return report_start_failure(s->id, "Invalid job specification");
    }

    struct running_job *job = allocate_job();
    if (job == NULL)
        return report_start_failure(s->id, "No free execution slots available");

    /* Remove stale state in case a previous worker died before cleanup. */
    jobsetup_cleanup(s->id);
    if (create_job_dirs(s->id) < 0) {
        char reason[OSN_MAX_REASON];
        snprintf(reason, sizeof(reason), "Could not create job directories: %s", strerror(errno));
        return report_start_failure(s->id, reason);
    }
    if (s->ckpt_data != NULL && restore_checkpoint(s->id, s->ckpt_data, s->ckpt_len) < 0) {
        char reason[OSN_MAX_REASON];
        snprintf(reason, sizeof(reason), "Could not restore checkpoint: %s", strerror(errno));
        return report_start_failure(s->id, reason);
    }

    char job_dir[EXEC_PATH_CAP];
    char output_path[EXEC_PATH_CAP];
    if (get_job_dir(s->id, job_dir, sizeof(job_dir)) < 0)
        return report_start_failure(s->id, "Job directory path is too long");

    int n = snprintf(output_path, sizeof(output_path), "%s/output.log", job_dir);
    if (n < 0 || (size_t)n >= sizeof(output_path))
        return report_start_failure(s->id, "Output log path is too long");

    /* Create output.log before fork so the parent can tail it while the job runs. */
    int create_flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    create_flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    create_flags |= O_NOFOLLOW;
#endif
    int create_fd = open(output_path, create_flags, 0600);
    if (create_fd < 0) {
        char reason[OSN_MAX_REASON];
        snprintf(reason, sizeof(reason), "Could not create output.log: %s", strerror(errno));
        return report_start_failure(s->id, reason);
    }
    if (close(create_fd) < 0) {
        char reason[OSN_MAX_REASON];
        snprintf(reason, sizeof(reason), "Could not close output.log: %s", strerror(errno));
        return report_start_failure(s->id, reason);
    }

    int log_flags = O_RDONLY;
#ifdef O_CLOEXEC
    log_flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    log_flags |= O_NOFOLLOW;
#endif
    int log_fd = open(output_path, log_flags);
    if (log_fd < 0) {
        char reason[OSN_MAX_REASON];
        snprintf(reason, sizeof(reason), "Could not open output.log for reading: %s",
                 strerror(errno));
        return report_start_failure(s->id, reason);
    }

    pid_t pid = fork();
    if (pid < 0) {
        char reason[OSN_MAX_REASON];
        snprintf(reason, sizeof(reason), "Could not fork job process: %s", strerror(errno));
        close(log_fd);
        return report_start_failure(s->id, reason);
    }

    if (pid == 0) {
        close(log_fd);

        if (setpgid(0, 0) < 0) {
            dprintf(STDERR_FILENO, "setpgid failed: %s\n", strerror(errno));
            _exit(126);
        }

        /* Follow the required setup order before redirecting job output. */
        char exec_path[EXEC_PATH_CAP];
        if (jobsetup_child(s, exec_path, sizeof(exec_path)) < 0) {
            dprintf(STDERR_FILENO, "job setup failed: %s\n", strerror(errno));
            _exit(126);
        }

        /* stdout/stderr go directly to the per-job file; the parent tails it. */
        int output_file_flags = O_WRONLY | O_APPEND;
#ifdef O_CLOEXEC
        output_file_flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        output_file_flags |= O_NOFOLLOW;
#endif
        int output_file_fd = open(OSN_OUTPUT_FILE, output_file_flags);
        if (output_file_fd < 0) {
            dprintf(STDERR_FILENO, "opening %s failed: %s\n",
                    OSN_OUTPUT_FILE, strerror(errno));
            _exit(126);
        }
        struct stat output_st;
        if (fstat(output_file_fd, &output_st) < 0) {
            int saved_errno = errno;
            close(output_file_fd);
            errno = saved_errno;
            dprintf(STDERR_FILENO, "Could not inspect %s: %s\n",
                    OSN_OUTPUT_FILE, strerror(errno));
            _exit(126);
        }
        if (!S_ISREG(output_st.st_mode)) {
            close(output_file_fd);
            errno = EINVAL;
            dprintf(STDERR_FILENO, "%s is not a regular file\n", OSN_OUTPUT_FILE);
            _exit(126);
        }
        if (dup2(output_file_fd, STDOUT_FILENO) < 0 ||
            dup2(output_file_fd, STDERR_FILENO) < 0) {
            dprintf(STDERR_FILENO, "output redirection failed: %s\n", strerror(errno));
            _exit(126);
        }
        if (output_file_fd > STDERR_FILENO)
            close(output_file_fd);

        /* Jobs are batch workloads; they must not consume the worker's stdin. */
        int null_fd = open("/dev/null", O_RDONLY);
        if (null_fd < 0) {
            dprintf(STDERR_FILENO, "opening /dev/null failed: %s\n", strerror(errno));
            _exit(126);
        }
        if (null_fd != STDIN_FILENO) {
            if (dup2(null_fd, STDIN_FILENO) < 0) {
                dprintf(STDERR_FILENO, "stdin redirection failed: %s\n", strerror(errno));
                _exit(126);
            }
            close(null_fd);
        }

        /* Do not leak the scheduler socket, transfer files, or worker pipes. */
        close_child_fds();

        char *child_argv[EXEC_MAX_ARGS];
        int ai;
        for (ai = 0; ai < EXEC_MAX_ARGS - 1 && s->argv[ai] != NULL; ai++)
            child_argv[ai] = s->argv[ai];
        child_argv[ai] = NULL;
        child_argv[0] = exec_path;
        execvp(exec_path, child_argv);
        dprintf(STDERR_FILENO, "execvp %s failed: %s\n", exec_path, strerror(errno));
        _exit(127);
    }

    /* Set the process group from both sides to avoid the fork/exec race. */
    if (setpgid(pid, pid) < 0 && errno != EACCES && errno != ESRCH)
        log_line("WORKER", "setpgid for job %d failed: %s", s->id, strerror(errno));

    memset(job, 0, sizeof(*job));
    job->active = 1;
    job->id = s->id;
    job->pid = pid;
    job->kill_requested = 0;
    job->kill_reason = KILL_DISCONNECT; /* sentinel; ignored unless kill_requested */
    job->sigkill_sent = 0;
    job->group_kill_sent = 0;
    job->log_fd = log_fd;
    job->output_offset = 0;
    job->time_limit_s = s->time_s;
    job->ram_mb = s->ram_mb;
    if (clock_gettime(CLOCK_MONOTONIC, &job->start_time) < 0)
        log_line("WORKER", "Could not read start time for job %d: %s", s->id, strerror(errno));

    log_line("WORKER", "Started job %d with PID %d", s->id, pid);
    return 0;
}


/* Forward only the newly appended bytes from output.log. */
static void drain_output(struct running_job *job)
{
    if (job == NULL || job->log_fd < 0 || job->output_eof)
        return;

    char buffer[OUTPUT_BUFFER_SIZE];
    for (;;) {
        ssize_t n = pread(job->log_fd, buffer, sizeof(buffer), job->output_offset);
        if (n > 0) {
            if (output_callback != NULL)
                output_callback(job->id, buffer, (size_t)n);
            job->output_offset += (off_t)n;
            continue;
        }
        if (n == 0)
            break; /* More bytes may be appended before the job exits. */
        if (errno == EINTR)
            continue;

        log_line("WORKER", "Could not read output.log for job %d: %s",
                 job->id, strerror(errno));
        close(job->log_fd);
        job->log_fd = -1;
        job->output_eof = 1;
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
    int time_limit_s = job->time_limit_s;
    int ram_mb = job->ram_mb;
    enum kill_reason kill_reason = job->kill_reason;

    int ok = 0;
    int exit_code = -1;
    int signal_number = 0;

    if (WIFEXITED(status)) {
        exit_code = WEXITSTATUS(status);

        if (exit_code == 0 && !job->kill_requested) {
            ok = 1;
        }
    } else if (WIFSIGNALED(status)) {
        signal_number = WTERMSIG(status);
    }

    /*
     * Pass an explicit has_kill_reason flag: KILL_CANCEL is enum value zero,
     * so the enum value itself cannot double as a "not supplied" sentinel.
     */
    const char *reason = build_diagnosis(id, ok, exit_code, signal_number,
                                         (unsigned long)job->peak_kb,
                                         time_limit_s, ram_mb,
                                         job->kill_requested, kill_reason,
                                         job->cpu_ms);

    log_line("WORKER",
             "Job %d finished: ok=%d exit=%d signal=%d peak=%llu KB cpu=%llu ms diagnosis=\"%s\"",
             id, ok, exit_code, signal_number,
             (unsigned long long)job->peak_kb,
             (unsigned long long)job->cpu_ms,
             reason != NULL ? reason : "");

    if (job->log_fd >= 0)
        close(job->log_fd);

    unsigned long peak_kb = (unsigned long)job->peak_kb;

    /* Release the slot before notifying the scheduler, but keep files alive
       until the final completion callback has been delivered. */
    memset(job, 0, sizeof(*job));

    if (done_callback != NULL)
        done_callback(id, ok, exit_code, signal_number, peak_kb, reason);

    /* All output has already been forwarded and the completion was reported. */
    jobsetup_cleanup(id);
}


/* Check whether any child processes have finished. */
void exec_on_sigchld(void)
{
    int status;
    pid_t pid;
    struct rusage usage;

    while ((pid = wait4(-1, &status, WNOHANG, &usage)) > 0) {
        for (int i = 0; i < EXEC_MAX_JOBS; i++) {
            if (jobs[i].active && jobs[i].pid == pid) {
                collect_wait_usage(&jobs[i], &usage);
                jobs[i].child_exited = 1;
                jobs[i].wait_status = status;
                clock_gettime(CLOCK_MONOTONIC, &jobs[i].exit_time);
                break;
            }
        }
    }

    if (pid < 0 && errno != ECHILD && errno != EINTR) {
        log_line("WORKER", "wait4 error: %s", strerror(errno));
    }
}

static int output_tail_expired(struct running_job *job)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
        return 0;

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
        log_line("WORKER", "Could not read monotonic clock: %s",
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

/* Send SIGKILL if a migrating job ignores SIGTERM for the configured grace. */
static void check_termination_escalation(struct running_job *job)
{
    if (job == NULL || !job->active || !job->kill_requested ||
        job->kill_reason != KILL_MIGRATE || job->sigkill_sent)
        return;

    /* The leader may have exited while descendants remain in its process group. */
    if (job->child_exited && !process_group_exists(job->pid)) {
        job->sigkill_sent = 1;
        return;
    }

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
        log_line("WORKER",
                 "Could not check termination deadline for job %d: %s",
                 job->id, strerror(errno));
        return;
    }

    time_t elapsed_seconds = now.tv_sec - job->term_time.tv_sec;
    long elapsed_nanoseconds = now.tv_nsec - job->term_time.tv_nsec;
    if (elapsed_nanoseconds < 0)
        elapsed_seconds--;
    if (elapsed_seconds < TERMINATION_GRACE_SECONDS)
        return;

    if (signal_process_group(job->pid, SIGKILL) == 0) {
        job->sigkill_sent = 1;
        job->group_kill_sent = 1;
        log_line("WORKER", "Migration grace expired; sent SIGKILL to job %d", job->id);
    } else if (errno == ESRCH) {
        job->sigkill_sent = 1;
        log_line("WORKER", "Job %d process group exited during migration grace", job->id);
    } else {
        /* Keep retrying on the next tick instead of falsely marking it killed. */
        log_line("WORKER", "Could not send migration SIGKILL to job %d: %s",
                 job->id, strerror(errno));
    }
}

/* Called periodically by the worker. */
void exec_tick(void)
{
    /* Check wall-clock time limits and memory limits (macOS). */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (!jobs[i].active || jobs[i].child_exited) {
            continue;
        }

        collect_process_stats(&jobs[i]);

        /* Wall-clock timeout check */
        if (!jobs[i].kill_requested && has_timed_out(&jobs[i])) {
            log_line("WORKER",
                     "Job %d exceeded its %d-second time limit",
                     jobs[i].id,
                     jobs[i].time_limit_s);

            exec_kill(jobs[i].id, KILL_TIMEOUT);
            continue;  /* kill_requested now set, will be handled in next tick */
        }

        /* macOS RSS OOM check - RLIMIT_AS not enforced */
        #ifdef __APPLE__
        if (!jobs[i].kill_requested && jobs[i].ram_mb > 0) {
            uint64_t ram_limit_kb = (uint64_t)jobs[i].ram_mb * 1024U;
            if (jobs[i].rss_kb > ram_limit_kb) {
                log_line("WORKER",
                         "Job %d exceeded its %d MB memory limit (RSS: %llu MB)",
                         jobs[i].id,
                         jobs[i].ram_mb,
                         (unsigned long long)(jobs[i].rss_kb / 1024U));
                exec_kill(jobs[i].id, KILL_OOM);
                continue;
            }
        }
        #endif
    }

    /* Read available output. */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active) {
            drain_output(&jobs[i]);
        }
    }

    /* Reap completed children first. */
    exec_on_sigchld();

    /* Escalate jobs that have not exited after SIGTERM (MIGRATE only). */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active) {
            check_termination_escalation(&jobs[i]);
        }
    }

    /* Drain remaining output and do not report completion while descendants live. */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        struct running_job *job = &jobs[i];

        if (!job->active || !job->child_exited)
            continue;

        drain_output(job);

        /*
         * The direct child has exited. Allow 500 ms for trailing output.  A
         * MIGRATE request is special: descendants get the full two-second
         * SIGTERM grace even if they keep the output pipe open.
         */
        if (!job->output_eof && output_tail_expired(job)) {
            if (job->kill_requested && job->kill_reason == KILL_MIGRATE &&
                !job->sigkill_sent && process_group_exists(job->pid)) {
                continue;
            }

            if (process_group_exists(job->pid) && !job->group_kill_sent) {
                if (signal_process_group(job->pid, SIGKILL) == 0 || errno == ESRCH) {
                    job->group_kill_sent = 1;
                    log_line("WORKER", "Stopped remaining descendants of job %d", job->id);
                } else {
                    log_line("WORKER", "Could not stop descendants of job %d: %s",
                             job->id, strerror(errno));
                }
            }

            /* Final read after the group has been signalled. */
            drain_output(job);
            if (process_group_exists(job->pid))
                continue;

            job->output_eof = 1;
            if (job->log_fd >= 0) {
                close(job->log_fd);
                job->log_fd = -1;
            }
        }

        if (job->output_eof) {
            if (process_group_exists(job->pid)) {
                /* A migrating job's group is allowed to live until SIGKILL. */
                if (job->kill_requested && job->kill_reason == KILL_MIGRATE &&
                    !job->sigkill_sent)
                    continue;

                if (!job->group_kill_sent) {
                    if (signal_process_group(job->pid, SIGKILL) == 0 || errno == ESRCH) {
                        job->group_kill_sent = 1;
                        log_line("WORKER", "Killed remaining process group for job %d", job->id);
                    } else {
                        log_line("WORKER", "Could not kill remaining process group for job %d: %s",
                                 job->id, strerror(errno));
                    }
                }
                if (process_group_exists(job->pid))
                    continue;
            }
            finish_job(job);
        }
    }

}


/* Request termination of a particular job.
 * - CANCEL, PREEMPT, TIMEOUT, OOM, DISCONNECT: SIGKILL to process group
 * - MIGRATE: SIGTERM to process group, then SIGKILL after 2s grace */
void exec_kill(int id, enum kill_reason reason)
{
    struct running_job *job = find_job(id);

    if (job == NULL) {
        log_line("WORKER", "Cannot kill job %d: not running", id);
        return;
    }

    /* Preserve the first scheduler-requested termination reason. */
    if (job->kill_requested)
        return;

    job->kill_requested = 1;
    job->kill_reason = reason;
    job->sigkill_sent = 0;
    job->group_kill_sent = 0;

    switch (reason) {
    case KILL_CANCEL:
    case KILL_PREEMPT:
    case KILL_TIMEOUT:
    case KILL_OOM:
    case KILL_DISCONNECT:
        if (signal_process_group(job->pid, SIGKILL) == 0) {
            job->sigkill_sent = 1;
            job->group_kill_sent = 1;
            log_line("WORKER", "Sent SIGKILL to process group of job %d", id);
        } else if (errno == ESRCH) {
            job->sigkill_sent = 1;
            job->group_kill_sent = 1;
            log_line("WORKER", "Job %d process group already gone", id);
        } else {
            log_line("WORKER", "Could not send SIGKILL to job %d: %s",
                     id, strerror(errno));
        }
        break;

    case KILL_MIGRATE:
        if (clock_gettime(CLOCK_MONOTONIC, &job->term_time) < 0) {
            /* A zero timestamp makes the next tick escalate immediately. */
            job->term_time.tv_sec = 0;
            job->term_time.tv_nsec = 0;
            log_line("WORKER", "Could not read clock for job %d: %s",
                     id, strerror(errno));
        }
        if (signal_process_group(job->pid, SIGTERM) == 0) {
            log_line("WORKER", "Sent SIGTERM to process group of job %d (migrate)", id);
        } else if (errno == ESRCH) {
            job->sigkill_sent = 1;
            job->group_kill_sent = 1;
            log_line("WORKER", "Job %d process group already gone", id);
        } else {
            log_line("WORKER", "Could not send SIGTERM to job %d: %s",
                     id, strerror(errno));
        }
        break;

    default:
        /* Unknown reasons are treated conservatively as immediate cancellation. */
        job->kill_reason = KILL_CANCEL;
        if (signal_process_group(job->pid, SIGKILL) == 0 || errno == ESRCH) {
            job->sigkill_sent = 1;
            job->group_kill_sent = 1;
        }
        break;
    }
}



/* Terminate every running job synchronously (used on scheduler disconnect).
 * SIGKILL every job's process group, reap, call done_cb, remove job dirs. */
void exec_kill_all(void)
{
    /* Disconnect overrides an earlier migrate/cancel while the worker exits. */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        struct running_job *job = &jobs[i];
        if (!job->active)
            continue;
        job->kill_requested = 1;
        job->kill_reason = KILL_DISCONNECT;
        if (signal_process_group(job->pid, SIGKILL) == 0 || errno == ESRCH) {
            job->sigkill_sent = 1;
            job->group_kill_sent = 1;
        } else {
            log_line("WORKER", "Could not kill job %d during disconnect: %s",
                     job->id, strerror(errno));
        }
    }

    /* Give direct children and their process groups up to three seconds to exit. */
    const struct timespec pause = { .tv_sec = 0, .tv_nsec = 100000000L };
    for (int attempt = 0; attempt < 30; attempt++) {
        int remaining = 0;
        for (int i = 0; i < EXEC_MAX_JOBS; i++) {
            struct running_job *job = &jobs[i];
            if (!job->active)
                continue;

            if (!job->child_exited) {
                int status = 0;
                struct rusage usage;
                pid_t r = wait4(job->pid, &status, WNOHANG, &usage);
                if (r == job->pid) {
                    collect_wait_usage(job, &usage);
                    job->child_exited = 1;
                    job->wait_status = status;
                    (void)clock_gettime(CLOCK_MONOTONIC, &job->exit_time);
                } else if (r < 0 && errno == ECHILD) {
                    job->child_exited = 1;
                    job->wait_status = 0;
                    (void)clock_gettime(CLOCK_MONOTONIC, &job->exit_time);
                }
            }

            if (!job->child_exited || process_group_exists(job->pid))
                remaining++;
        }
        if (remaining == 0)
            break;
        (void)nanosleep(&pause, NULL);
    }

    /* Last-resort signal, final output drain, and completion reporting. */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        struct running_job *job = &jobs[i];
        if (!job->active)
            continue;

        (void)signal_process_group(job->pid, SIGKILL);

        /* SIGKILL is asynchronous. Give descendants a short window to exit
           before draining the final bytes and removing their working tree. */
        for (int attempt = 0; attempt < 10 && process_group_exists(job->pid); attempt++)
            (void)nanosleep(&pause, NULL);

        if (!job->child_exited) {
            int status = 0;
            struct rusage usage;
            pid_t r;
            do {
                r = wait4(job->pid, &status, 0, &usage);
            } while (r < 0 && errno == EINTR);
            if (r == job->pid) {
                job->wait_status = status;
                collect_wait_usage(job, &usage);
            } else {
                job->wait_status = 0;
            }
            job->child_exited = 1;
            (void)clock_gettime(CLOCK_MONOTONIC, &job->exit_time);
        }

        if (job->log_fd >= 0)
            drain_output(job);
        if (job->log_fd >= 0) {
            close(job->log_fd);
            job->log_fd = -1;
        }
        job->output_eof = 1;
        finish_job(job);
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