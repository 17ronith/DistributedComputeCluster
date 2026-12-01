#define _DEFAULT_SOURCE   // getloadavg()
#include "exec.h"
#include "cache.h"
#include "ckpt_poll.h"
#include "transfer.h"
#include "log.h"
#include "net.h"
#include "proto.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define TAG "WORKER"
#define MAX_RUNNING 128

static int  cores, ram_mb, gpu;
static int  machine_cores;
static int  disc_port = OSN_DISCOVERY_DEFAULT_PORT;
static char fallback_ip[64];
static int  fallback_port;

static struct conn sched;        // our connection to the scheduler
static int  connected, worker_id, draining;
static int  sigchld_pipe[2];

static long now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

static void usage(void) {
    fprintf(stderr, "Usage: ./worker [<scheduler_ip> <scheduler_port>] -cores <num> -ram <MB> "
                    "[-gpu <num>] [-discovery-port <port>]\n");
    exit(1);
}

static int to_int(const char *s, int *out) {
    if (!s) return 0;
    char *end;
    long v = strtol(s, &end, 10);
    if (*s == '\0' || *end != '\0') return 0;
    *out = (int)v;
    return 1;
}

static void parse_args(int argc, char **argv) {
    int k = 1;
    // Optional fallback address first: anything not starting with '-'.
    if (k < argc && argv[k][0] != '-') {
        if (k + 1 >= argc || !to_int(argv[k + 1], &fallback_port) ||
            fallback_port < 1 || fallback_port > 65535) usage();
        snprintf(fallback_ip, sizeof fallback_ip, "%s", argv[k]);
        k += 2;
    }
    cores = ram_mb = -1;
    for (; k < argc; k += 2) {
        if (k + 1 >= argc) usage();
        int ok = 0;
        if (strcmp(argv[k], "-cores") == 0) ok = to_int(argv[k + 1], &cores);
        else if (strcmp(argv[k], "-ram") == 0) ok = to_int(argv[k + 1], &ram_mb);
        else if (strcmp(argv[k], "-gpu") == 0) ok = to_int(argv[k + 1], &gpu);
        else if (strcmp(argv[k], "-discovery-port") == 0) ok = to_int(argv[k + 1], &disc_port);
        else usage();
        if (!ok) usage();
    }
    if (cores < 1 || ram_mb < 1 || gpu < 0 || disc_port < 1 || disc_port > 65535) usage();
}

// Never offer more than the machine really has (spec 2B). GPUs aren't checked.
static void clamp_capacity(void) {
    machine_cores = (int)sysconf(_SC_NPROCESSORS_ONLN);
    long long ram = (long long)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE) / (1024 * 1024);
    if (machine_cores > 0 && cores > machine_cores) {
        log_line(TAG, "WARNING: -cores %d is more than this machine has; using %d.", cores, machine_cores);
        cores = machine_cores;
    }
    if (ram > 0 && ram_mb > ram) {
        log_line(TAG, "WARNING: -ram %d is more than this machine has; using %lld.", ram_mb, ram);
        ram_mb = (int)ram;
    }
    if (machine_cores < 1) machine_cores = cores;
}

//               =====
// Talking to the job runner
//                       =

static void on_output(int id, const char *buf, size_t n) {
    if (!connected) return;
    struct msg_job_hdr h = { id };
    // Split big reads so no frame goes over the size limit.
    while (n > 0) {
        size_t part = n > OSN_FILE_CHUNK ? OSN_FILE_CHUNK : n;
        frame_send2(&sched, MSG_JOB_OUTPUT, &h, sizeof h, buf, (uint32_t)part);
        buf += part;
        n -= part;
    }
}

static void on_done(int id, int ok, int exit_code, int sig, unsigned long peak_kb, const char *reason) {
    if (ok) log_line(TAG, "Job %d COMPLETED", id);
    else log_line(TAG, "Job %d FAILED: %s", id, reason);

    cache_release(id);   // its program may be evicted again from now on

    // Its last checkpoint (e.g. written on a migrate's SIGTERM) goes out before
    // JOB_DONE, so the scheduler has it before the job starts anywhere else.
    ckpt_poll(id);
    ckpt_forget(id);

    if (!connected) return;
    struct msg_job_done d;
    memset(&d, 0, sizeof d);
    d.job_id = id;
    d.ok = ok;
    d.exit_code = exit_code;
    d.signal = sig;
    d.peak_kb = peak_kb;
    snprintf(d.reason, sizeof d.reason, "%s", reason ? reason : "");
    frame_send(&sched, MSG_JOB_DONE, &d, sizeof d);
}
// A job wrote a new checkpoint (14): pass it to the scheduler.
static void send_checkpoint(int id, const char *data, size_t len) {
    if (!connected) return;
    struct msg_checkpoint m = { id, 0, (uint32_t)len };   // the scheduler numbers them
    frame_send2(&sched, MSG_CHECKPOINT_UP, &m, sizeof m, data, (uint32_t)len);
}

// this is just so the worker still builds and runs Milestone 1 without it. "weak" means hers
__attribute__((weak)) void drain_init(void (*cb)(void)) { (void)cb; }
__attribute__((weak)) void drain_stdin_line(const char *line) { (void)line; }
__attribute__((weak)) void drain_check(void) {}

static void on_drain(void) {
    if (draining) return;
    draining = 1;
    log_line(TAG, "Draining initiated locally; no new jobs should be assigned.");
    if (connected) {
        frame_send(&sched, MSG_DRAIN, NULL, 0);
        log_line(TAG, "Sent DRAIN notification to scheduler.");
    }
}

static void on_sigchld(int sig) {
    (void)sig;
    int saved = errno;
    char b = 1;
    (void)!write(sigchld_pipe[1], &b, 1);   // wake the main loop
    errno = saved;
}



// The file currently arriving (between FILE_BEGIN and FILE_END).
static char incoming_sha1[OSN_SHA1_HEX], incoming_name[OSN_MAX_NAME];

// Tell the scheduler every hash we hold (13): on connect and after evicting.
static void send_inventory(void) {
    static struct sha1_hex list[1024];
    int n = cache_list(list, 1024);
    struct msg_inventory inv = { (uint32_t)n };
    frame_send2(&sched, MSG_CACHE_INVENTORY, &inv, sizeof inv, list, (uint32_t)(n * sizeof list[0]));
}

static void assign_job(const struct msg_assign_job *a) {
    char name[OSN_MAX_NAME];
    snprintf(name, sizeof name, "%.*s", (int)sizeof a->name, a->name);
    log_line(TAG, "Job %d ASSIGNED, forking...", a->job_id);

    struct job_spec s;
    memset(&s, 0, sizeof s);
    s.id = a->job_id;
    s.argv[0] = name;
    s.cores = (int)a->cores;
    s.ram_mb = (int)a->ram_mb;
    s.time_s = (int)a->time_s;
    s.gpu = (int)a->gpu;
    s.prio = (int)a->prio;

    if (a->flags & JOBF_HAS_BINARY) {
        char sha1[OSN_SHA1_HEX];
        snprintf(sha1, sizeof sha1, "%.*s", OSN_SHA1_HEX - 1, a->sha1);
        const char *path = cache_find(sha1);
        if (!path) {
            // Not here (deleted, or evicted): ask for the full file. The
            // scheduler resends it with ASSIGN_JOB, and the job starts then.
            log_line(TAG, "Job %d: program %s (sha1 %.8s...) not in cache, asking for it",
                     a->job_id, name, sha1);
            struct msg_cache_ref miss;
            memset(&miss, 0, sizeof miss);
            miss.job_id = a->job_id;
            snprintf(miss.sha1, sizeof miss.sha1, "%s", sha1);
            frame_send(&sched, MSG_CACHE_MISS, &miss, sizeof miss);
            return;
        }
        s.binary_path = path;
        cache_use(a->job_id, sha1);   // protects it from eviction, counts as "used"
    }
    // The scheduler sent the job's checkpoint first (14): restore it into the job dir.
    if (a->flags & JOBF_HAS_CHECKPOINT) {
        s.ckpt_data = ckpt_restore_get(a->job_id, &s.ckpt_len);
        if (s.ckpt_data)
            log_line(TAG, "Job %d: resuming from a saved checkpoint (%zu bytes)", a->job_id, s.ckpt_len);
        else
            log_line(TAG, "Job %d: checkpoint expected but none arrived, starting from scratch", a->job_id);
    }
    exec_start(&s);       // reports failures through on_done itself
    ckpt_restore_drop(a->job_id);
    ckpt_baseline(a->job_id);   // the restored file isn't a new checkpoint
}

static void handle_frame(uint32_t type, struct buf *pl) {
    switch (type) {
    case MSG_REGISTER_ACK:
        if (pl->len == sizeof(struct msg_register_ack)) {
            worker_id = (int)((const struct msg_register_ack *)pl->data)->worker_id;
            log_set_worker_id(worker_id);
            log_line(TAG, "Registered successfully. ID: %d. Capacity: %d Cores, %dMB RAM, %d GPU.",
                     worker_id, cores, ram_mb, gpu);
            log_line(TAG, "Heartbeat active. Waiting for jobs...");
        }
        break;
    case MSG_FILE_BEGIN:
        if (pl->len == sizeof(struct msg_file_begin)) {
            const struct msg_file_begin *fb = (const void *)pl->data;
            snprintf(incoming_sha1, sizeof incoming_sha1, "%.*s", OSN_SHA1_HEX - 1, fb->sha1);
            snprintf(incoming_name, sizeof incoming_name, "%.*s", (int)sizeof fb->name, fb->name);
            if (transfer_begin(fb) < 0) log_line(TAG, "Could not save incoming program file");
        }
        break;
    case MSG_FILE_CHUNK:
        transfer_chunk(pl->data, pl->len);
        break;
    case MSG_FILE_END: {
        const char *tmp = transfer_end();
        int evicted = 0;
        if (!tmp) { log_line(TAG, "Program file transfer failed"); break; }
        if (cache_add(tmp, incoming_sha1, incoming_name, &evicted))
            log_line(TAG, "Cached %s (sha1 %.8s...)", incoming_name, incoming_sha1);
        if (evicted) send_inventory();   // so it never hints a file we've deleted
        break;
    }
    case MSG_CACHED_HINT:
        if (pl->len == sizeof(struct msg_cache_ref)) {
            const struct msg_cache_ref *h = (const void *)pl->data;
            log_line(TAG, "Job %d: using cached program (sha1 %.8s...)", h->job_id, h->sha1);
        }
        break;
    case MSG_ASSIGN_JOB:
        if (pl->len == sizeof(struct msg_assign_job))
            assign_job((const struct msg_assign_job *)pl->data);
        break;
    case MSG_CHECKPOINT_DATA:
        if (pl->len >= sizeof(struct msg_checkpoint)) {
            const struct msg_checkpoint *m = (const void *)pl->data;
            if (pl->len == sizeof *m + (size_t)m->size) {
                ckpt_restore_save(m->job_id, pl->data + sizeof *m, m->size);
                log_line(TAG, "Job %d: received checkpoint #%u (%u bytes)", m->job_id, m->seq, m->size);
            }
        }
        break;
    case MSG_KILL_JOB:
        if (pl->len == sizeof(struct msg_kill_job)) {
            const struct msg_kill_job *k = (const void *)pl->data;
            exec_kill(k->job_id, (enum kill_reason)k->reason);
        }
        break;
    default:
        break;   // later milestones
    }
}

static void send_heartbeat(void) {
    struct job_telem t[MAX_RUNNING];
    int n = exec_telemetry(t, MAX_RUNNING);
    double load = 0;
    getloadavg(&load, 1);
    double pct = load / machine_cores * 100.0;
    struct msg_heartbeat hb = { (uint32_t)(pct > 100 ? 100 : pct), (uint32_t)n };
    frame_send2(&sched, MSG_HEARTBEAT, &hb, sizeof hb, t, (uint32_t)(n * sizeof t[0]));
}
// Discovery first, then the fallback address. Exits if neither exists.
static int connect_to_scheduler(void) {
    char ip[64];
    uint16_t port;
    log_line(TAG, "Looking for scheduler via UDP discovery (port %d)...", disc_port);
    if (discover((uint16_t)disc_port, ip, sizeof ip, &port) == 0) {
        log_line(TAG, "Scheduler found at %s:%u.", ip, port);
    } else if (fallback_ip[0]) {
        log_line(TAG, "No discovery reply, using fallback %s:%d.", fallback_ip, fallback_port);
        snprintf(ip, sizeof ip, "%s", fallback_ip);
        port = (uint16_t)fallback_port;
    } else {
        log_line(TAG, "ERROR: No discovery reply and no fallback address given. Exiting.");
        exit(1);
    }

    log_line(TAG, "Connecting to scheduler at %s:%u...", ip, port);
    int fd = tcp_connect(ip, port);
    if (fd < 0) {
        log_line(TAG, "Could not connect to %s:%u.", ip, port);
        return -1;
    }
    set_nonblock(fd);
    conn_init(&sched, fd);
    line_sendf(&sched, "%s", TXT_WORKER_HELLO);
    struct msg_register r = { (uint32_t)cores, (uint32_t)ram_mb, (uint32_t)gpu };
    frame_send(&sched, MSG_REGISTER, &r, sizeof r);
    send_inventory();   // what we already have, e.g. after a restart (13)
    connected = 1;
    /* A drain may have been requested while discovery/connection was in progress. */
    if (draining) {
        frame_send(&sched, MSG_DRAIN, NULL, 0);
        log_line(TAG, "Sent deferred DRAIN notification after connecting.");
    }
    return 0;
}

// Kill everything and wait (up to ~3 s) until every job has been reaped.
static void kill_all_jobs(void) {
    exec_kill_all();
    for (int t = 0; t < 30 && exec_active_count() > 0; t++) {
        exec_on_sigchld();
        usleep(100000);
    }
    exec_on_sigchld();
}

static void read_stdin(int *stdin_open) {
    static char line[512];
    static size_t len;
    char b[256];
    ssize_t n = read(STDIN_FILENO, b, sizeof b);
    if (n <= 0) { *stdin_open = 0; return; }   // closed: stop watching it
    for (ssize_t k = 0; k < n; k++) {
        if (b[k] == '\n' || len == sizeof line - 1) {
            line[len] = '\0';
            drain_stdin_line(line);
            len = 0;
        } else {
            line[len++] = b[k];
        }
    }
}

// One connection's lifetime. Returns when the connection drops.
static void run_session(void) {
    int stdin_open = 1;
    long last_tick = 0, last_hb = now_ms();
    struct buf pl = {0};

    while (connected) {
        struct pollfd fds[3] = {
            { .fd = sched.fd, .events = POLLIN | (conn_pending(&sched) ? POLLOUT : 0) },
            { .fd = sigchld_pipe[0], .events = POLLIN },
            { .fd = stdin_open ? STDIN_FILENO : -1, .events = POLLIN },
        };
        poll(fds, 3, 100);

        if (fds[1].revents & POLLIN) {
            char junk[64];
            while (read(sigchld_pipe[0], junk, sizeof junk) > 0) {}
            exec_on_sigchld();
        }
        if (fds[2].revents & (POLLIN | POLLHUP)) read_stdin(&stdin_open);

        if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            int closed = conn_fill(&sched) < 0;
            uint32_t type;
            int r;
            while ((r = frame_next(&sched, &type, &pl)) == 1) handle_frame(type, &pl);
            if (closed || r < 0) connected = 0;
        }

        long t = now_ms();
        if (t - last_tick >= OSN_OUTPUT_POLL_MS) {
            last_tick = t;
            exec_tick();
            ckpt_poll_all();
            exec_on_sigchld();   // in case a wake-up was missed
            drain_check();
        }
        if (worker_id && t - last_hb >= OSN_HEARTBEAT_MS) {
            last_hb = t;
            send_heartbeat();
        }

        if (connected && conn_pending(&sched) && conn_flush(&sched) < 0) connected = 0;

        // Draining: once every job has finished and been reported, leave.
        if (draining && exec_active_count() == 0 && !conn_pending(&sched)) {
            log_line(TAG, "Drain complete (0 active jobs). Exiting gracefully.");
            conn_close(&sched);
            transfer_cleanup();
            exit(0);
        }
    }
    buf_free(&pl);
}

int main(int argc, char **argv) {
    parse_args(argc, argv);
    net_init();
    setvbuf(stdout, NULL, _IOLBF, 0);
    clamp_capacity();
    cache_init();

    // Self-pipe: the SIGCHLD handler writes a byte here to wake the loop.
    // Close-on-exec so jobs don't inherit it.
    if (pipe(sigchld_pipe) < 0) { perror("pipe"); return 1; }
    for (int k = 0; k < 2; k++) {
        fcntl(sigchld_pipe[k], F_SETFL, O_NONBLOCK);
        fcntl(sigchld_pipe[k], F_SETFD, FD_CLOEXEC);
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigchld;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);

    exec_init(on_output, on_done);
    ckpt_init(send_checkpoint);
    drain_init(on_drain);

    for (;;) {
        while (connect_to_scheduler() < 0) sleep(2);
        run_session();

        // Connection lost: kill our jobs, then come back as a brand-new worker (2B).
        log_line(TAG, "Lost connection to scheduler. Killing running jobs.");
        conn_close(&sched);
        kill_all_jobs();
        worker_id = 0;
        log_set_worker_id(0);
        if (draining) {
            log_line(TAG, "Drain complete (connection closed). Exiting.");
            transfer_cleanup();
            return 0;
        }
        sleep(1);
    }
}