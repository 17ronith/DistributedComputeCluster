// this is a simple stub so we can run jobs and build workers without needing a real scheduler or network connection.
#define _XOPEN_SOURCE 700   // needed for nftw() on Linux
#define _DEFAULT_SOURCE
#include "exec.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAX_JOBS 128

struct sjob {
    int    used;
    int    id;
    pid_t  pid;
    long   start_ms;
    long   deadline_ms;
    long   sigkill_at_ms;   // set during a migrate's 2-second grace period
    int    killed;
    enum kill_reason reason;
    off_t  out_off;         // how much of output.log we've already sent
    char   dir[64];
};

static struct sjob jobs[MAX_JOBS];
static out_cb  g_out;
static done_cb g_done;

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static struct sjob *find(int id) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (jobs[i].used && jobs[i].id == id) return &jobs[i];
    return NULL;
}

// Delete a folder and everything in it.
static int rm_entry(const char *p, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb; (void)flag; (void)ftw;
    return remove(p);
}

static void rm_tree(const char *dir) {
    nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}

static int copy_file(const char *src, const char *dst) {
    int in = open(src, O_RDONLY);
    if (in < 0) return -1;
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (out < 0) { close(in); return -1; }
    char b[65536];
    ssize_t n;
    int rc = 0;
    while ((n = read(in, b, sizeof b)) > 0)
        if (write(out, b, (size_t)n) != n) { rc = -1; break; }
    if (n < 0) rc = -1;
    close(in);
    close(out);
    return rc;
}

// Send any new output from output.log to the callback.
static void pump_output(struct sjob *j) {
    char path[128];
    snprintf(path, sizeof path, "%s/%s", j->dir, OSN_OUTPUT_FILE);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
    if (lseek(fd, j->out_off, SEEK_SET) == j->out_off) {
        char b[16384];
        ssize_t n;
        while ((n = read(fd, b, sizeof b)) > 0) {
            j->out_off += n;
            g_out(j->id, b, (size_t)n);
        }
    }
    close(fd);
}

static const char *kill_text(enum kill_reason r) {
    switch (r) {
    case KILL_CANCEL: return "Cancelled";
    case KILL_PREEMPT: return "Preempted";
    case KILL_MIGRATE: return "Migrated";
    case KILL_TIMEOUT: return "Wall-clock timeout exceeded";
    case KILL_OOM: return "Memory limit exceeded";
    case KILL_DISCONNECT: return "Worker lost connection to scheduler";
    }
    return "Killed";
}

void exec_init(out_cb on_output, done_cb on_done) {
    g_out = on_output;
    g_done = on_done;
    memset(jobs, 0, sizeof jobs);
}

const char *exec_checkpoint_dir(int id, char *buf, size_t cap) {
    snprintf(buf, cap, OSN_JOB_DIR_FMT "/%s", id, OSN_CHECKPOINT_SUBDIR);
    return buf;
}

int exec_start(const struct job_spec *s) {
    struct sjob *j = NULL;
    for (int i = 0; i < MAX_JOBS && !j; i++)
        if (!jobs[i].used) j = &jobs[i];
    if (!j || !s->argv[0]) {
        g_done(s->id, 0, -1, 0, 0, "Worker could not start job");
        return -1;
    }

    memset(j, 0, sizeof *j);
    j->id = s->id;
    snprintf(j->dir, sizeof j->dir, OSN_JOB_DIR_FMT, s->id);
    char ckpt[128];
    exec_checkpoint_dir(s->id, ckpt, sizeof ckpt);
    mkdir(j->dir, 0755);
    mkdir(ckpt, 0755);
    if (s->ckpt_data) {   // resume from a checkpoint saved elsewhere (14)
        char state[192];
        snprintf(state, sizeof state, "%s/%s", ckpt, OSN_CHECKPOINT_FILE);
        int fd = open(state, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || write(fd, s->ckpt_data, s->ckpt_len) != (ssize_t)s->ckpt_len) {
            if (fd >= 0) close(fd);
            g_done(s->id, 0, -1, 0, 0, "Worker could not restore checkpoint");
            rm_tree(j->dir);
            return -1;
        }
        close(fd);
    }

    // If the job is a file, copy it into the job folder and run it from there.
    char run_as[OSN_MAX_NAME + 2];
    if (s->binary_path) {
        const char *base = strrchr(s->argv[0], '/');
        base = base ? base + 1 : s->argv[0];
        char dst[512];
        snprintf(dst, sizeof dst, "%s/%s", j->dir, base);
        if (copy_file(s->binary_path, dst) < 0) {
            g_done(s->id, 0, -1, 0, 0, "Worker could not copy binary");
            rm_tree(j->dir);
            return -1;
        }
        snprintf(run_as, sizeof run_as, "./%s", base);
    } else {
        snprintf(run_as, sizeof run_as, "%s", s->argv[0]);
    }

    pid_t pid = fork();
    if (pid < 0) {
        g_done(s->id, 0, -1, 0, 0, "fork failed");
        rm_tree(j->dir);
        return -1;
    }
    if (pid == 0) {
        // Child: move into the job folder, send all output to output.log, run.
        setpgid(0, 0);  
        if (chdir(j->dir) < 0) _exit(127);
        setenv("OSN_CHECKPOINT_DIR", ckpt, 1);
        int out = open(OSN_OUTPUT_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out < 0) _exit(127);
        dup2(out, STDOUT_FILENO);
        dup2(out, STDERR_FILENO);
        close(out);
        execvp(run_as, s->argv);
        _exit(127);   // only reached if the program couldn't be started
    }
    setpgid(pid, pid);
    j->used = 1;
    j->pid = pid;
    j->start_ms = now_ms();
    j->deadline_ms = s->time_s > 0 ? j->start_ms + s->time_s * 1000L : 0;
    return 0;
}

void exec_kill(int id, enum kill_reason r) {
    struct sjob *j = find(id);
    if (!j || j->killed) return;
    j->killed = 1;
    j->reason = r;
    if (r == KILL_MIGRATE) {
        kill(-j->pid, SIGTERM);   // ask nicely, force-kill later in exec_tick
        j->sigkill_at_ms = now_ms() + OSN_MIGRATE_GRACE_S * 1000L;
    } else {
        kill(-j->pid, SIGKILL);
    }
}

void exec_kill_all(void) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (jobs[i].used) exec_kill(jobs[i].id, KILL_DISCONNECT);
}

void exec_tick(void) {
    long t = now_ms();
    for (int i = 0; i < MAX_JOBS; i++) {
        struct sjob *j = &jobs[i];
        if (!j->used) continue;
        pump_output(j);
        if (j->sigkill_at_ms && t >= j->sigkill_at_ms) {
            kill(-j->pid, SIGKILL);
            j->sigkill_at_ms = 0;
        }
        if (!j->killed && j->deadline_ms && t >= j->deadline_ms)
            exec_kill(j->id, KILL_TIMEOUT);
    }
}

// Collect every finished job and report how it ended.
void exec_on_sigchld(void) {
    int st;
    pid_t pid;
    while ((pid = waitpid(-1, &st, WNOHANG)) > 0) {
        struct sjob *j = NULL;
        for (int i = 0; i < MAX_JOBS && !j; i++)
            if (jobs[i].used && jobs[i].pid == pid) j = &jobs[i];
        if (!j) continue;

        pump_output(j);   // send the last of the output before saying it's done

        char reason[OSN_MAX_REASON] = "";
        int ok = 0, code = -1, sig = 0;
        if (j->killed) {
            if (j->reason == KILL_TIMEOUT)
                snprintf(reason, sizeof reason, "%s (%lds limit)", kill_text(j->reason),
                         (j->deadline_ms - j->start_ms) / 1000);
            else
                snprintf(reason, sizeof reason, "%s", kill_text(j->reason));
            if (WIFSIGNALED(st)) sig = WTERMSIG(st);
        } else if (WIFEXITED(st)) {
            code = WEXITSTATUS(st);
            ok = (code == 0);
            if (!ok) snprintf(reason, sizeof reason, "Exited with code %d", code);
        } else if (WIFSIGNALED(st)) {
            sig = WTERMSIG(st);
            snprintf(reason, sizeof reason, "Terminated by signal %d (%s)", sig, strsignal(sig));
        }

        g_done(j->id, ok, code, sig, 0, reason);
        rm_tree(j->dir);
        j->used = 0;
    }
}

// No real measurements in the stub: just job IDs with zeros.
int exec_telemetry(struct job_telem *out, int max) {
    int n = 0;
    for (int i = 0; i < MAX_JOBS && n < max; i++) {
        if (!jobs[i].used) continue;
        memset(&out[n], 0, sizeof out[n]);
        out[n].job_id = jobs[i].id;
        n++;
    }
    return n;
}

int exec_active_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_JOBS; i++) n += jobs[i].used;
    return n;
}



static volatile sig_atomic_t drain_flag;
static int drain_fired;
static void (*drain_cb)(void);

// Ctrl+C only sets a flag; drain_check() does the real work.
static void on_sigint(int sig) { (void)sig; drain_flag = 1; }

void drain_init(void (*on_drain)(void)) {
    drain_cb = on_drain;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
}

void drain_stdin_line(const char *line) {
    while (*line == ' ' || *line == '\t') line++;
    if (strncmp(line, "drain", 5) == 0 &&
        (line[5] == '\0' || line[5] == ' ' || line[5] == '\n' || line[5] == '\r'))
        drain_flag = 1;
    drain_check();
}

void drain_check(void) {
    if (drain_flag && !drain_fired) {
        drain_fired = 1;
        if (drain_cb) drain_cb();
    }
}