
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
#include <fcntl.h>
#include <limits.h>

#define EXEC_MAX_JOBS 128
#define EXEC_PATH_CAP 4096
#define OUTPUT_BUFFER_SIZE 4096

struct running_job {
    int active;
    int id;
    pid_t pid;

    int kill_requested;
    enum kill_reason kill_reason;

    int output_fd;
    int log_fd;
    int output_eof;

    int child_exited;
    int wait_status;
};

static struct running_job jobs[EXEC_MAX_JOBS];

static void child_exec(const struct job_spec *s, int pipe_write_fd);
static void drain_output(struct running_job *job);
static void finish_job(struct running_job *job);

static out_cb output_callback = NULL;
static done_cb done_callback = NULL;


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
 * write() may write fewer bytes than requested, so keep going.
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

    /* Construct the output.log path. */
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

    /* Open output.log. Start with an empty file for this job. */
    int log_fd = open(output_path,
                      O_WRONLY | O_CREAT | O_TRUNC,
                      0600);

    if (log_fd < 0) {
        perror("open output.log");
        return -1;
    }

    /* Create the pipe used for child output. */
    int pipefd[2];

    if (pipe(pipefd) < 0) {
        perror("pipe");
        close(log_fd);
        return -1;
    }

    /*
     * Make the parent's read end nonblocking.
     * This prevents exec_tick() from getting stuck waiting
     * when there is currently no output available.
     */
    int flags = fcntl(pipefd[0], F_GETFL);

    if (flags < 0 ||
        fcntl(pipefd[0], F_SETFL, flags | O_NONBLOCK) < 0) {
        perror("fcntl");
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

    /* Parent process does not write into the pipe. */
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
 * Execute the requested command inside the child process.
 * Redirect both stdout and stderr into the pipe first.
 */
static void child_exec(const struct job_spec *s, int pipe_write_fd)
{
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

    execvp(s->argv[0], s->argv);

    perror("execvp");
    _exit(127);
}


/*
 * Read available bytes from the pipe.
 * Save them to output.log and send them to the output callback.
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
            /* Save output to the job's output.log file. */
            if (job->log_fd >= 0) {
                if (write_all(job->log_fd, buffer, (size_t)n) < 0) {
                    log_line("EXEC", "Could not write job %d output.log: %s",
                             job->id, strerror(errno));

                    close(job->log_fd);
                    job->log_fd = -1;
                }
            }

            /* Send the newly received bytes to the callback. */
            if (output_callback != NULL) {
                output_callback(job->id, buffer, (size_t)n);
            }

            continue;
        }

        if (n == 0) {
            /* EOF: the child has closed its output pipe. */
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
            /* No more bytes are available right now. */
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


/* Handle a completed child after its output has been drained. */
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

    /* Free the slot before calling the callback. */
    memset(job, 0, sizeof(*job));

    if (done_callback != NULL) {
        done_callback(id, ok, exit_code, signal_number, 0, reason);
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
                break;
            }
        }
    }

    if (pid < 0 && errno != ECHILD && errno != EINTR) {
        log_line("EXEC", "waitpid error: %s", strerror(errno));
    }
}


/* Called periodically by the worker. */
void exec_tick(void)
{
    /*
     * First, collect output that is already available.
     */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (jobs[i].active) {
            drain_output(&jobs[i]);
        }
    }

    /*
     * Check whether any child has exited.
     */
    exec_on_sigchld();

    /*
     * Drain again because the child may have exited
     * after producing its final bytes.
     */
    for (int i = 0; i < EXEC_MAX_JOBS; i++) {
        if (!jobs[i].active) {
            continue;
        }

        drain_output(&jobs[i]);

        /*
         * Do not report completion until:
         * 1. The child has exited.
         * 2. All output has been read from the pipe.
         */
        if (jobs[i].child_exited && jobs[i].output_eof) {
            finish_job(&jobs[i]);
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

    job->kill_requested = 1;
    job->kill_reason = reason;

    if (kill(job->pid, SIGTERM) < 0) {
        log_line("EXEC", "Could not terminate job %d: %s",
                 id, strerror(errno));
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


/* Temporary telemetry implementation. */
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
