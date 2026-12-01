#ifndef EXEC_H
#define EXEC_H

#include <stddef.h>
#include "../common/proto.h"   // for enum kill_reason and struct job_telem

#define EXEC_MAX_ARGS 64

// Everything needed to start one job.
struct job_spec {
    int   id;
    char *argv[EXEC_MAX_ARGS];  // ends with NULL; argv[0] is the command or file name
    int   cores, ram_mb, time_s, gpu, prio;
    const char *binary_path;    // file to copy into the job folder, or NULL to run argv[0] as a normal command
    const char *ckpt_data;      // saved checkpoint to restore as checkpoint/state (section 14), or NULL
    size_t      ckpt_len;
};

// Called with new output from the job.
typedef void (*out_cb)(int id, const char *buf, size_t n);

// Called once when a job ends, after all its output has been sent.
// ok = 1 if it exited with code 0. reason = why it failed, "" if ok.
typedef void (*done_cb)(int id, int ok, int exit_code, int signal,
                        unsigned long peak_kb, const char *reason);

void exec_init(out_cb on_output, done_cb on_done);

int  exec_start(const struct job_spec *s);


void exec_kill(int id, enum kill_reason r);
void exec_kill_all(void);      // used when the worker loses the scheduler

void exec_tick(void);          // call every 500 ms: output, time limits, memory
void exec_on_sigchld(void);    // call when a child process has finished

int  exec_telemetry(struct job_telem *out, int max);   // returns how many filled in
int  exec_active_count(void);
const char *exec_checkpoint_dir(int id, char *buf, size_t cap);

// Draining (section 9).
void drain_init(void (*on_drain)(void));
void drain_stdin_line(const char *line);
void drain_check(void);

#endif // EXEC_H