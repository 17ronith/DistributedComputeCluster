/*
 * exec_driver: run one job through the execution engine with no scheduler or
 * network, and print what the engine reports.
 *
 *   exec_driver [-bin PATH] [-time SEC] [-ram MB] [-telem] [-kill REASON@SEC]
 *               -- command [args...]
 *
 * -bin copies PATH into the job directory and runs it (like a cached program);
 * without it the command is run by name. -kill sends exec_kill() with REASON
 * (CANCEL, PREEMPT, MIGRATE, TIMEOUT, OOM, DISCONNECT) SEC seconds after start.
 */
#define _POSIX_C_SOURCE 200809L

#include "exec.h"
#include "../common/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void on_output(int id, const char *buf, size_t n)
{
    printf("[JOB %d OUTPUT] ", id);
    fwrite(buf, 1, n, stdout);
    fflush(stdout);
}

static void on_done(int id, int ok, int exit_code,
                    int signal_number, unsigned long peak_kb,
                    const char *reason)
{
    printf("\n========== JOB FINISHED ==========\n");
    printf("Job ID: %d\n", id);
    printf("Success: %s\n", ok ? "YES" : "NO");
    printf("Exit code: %d\n", exit_code);
    printf("Signal: %d\n", signal_number);
    printf("Peak memory: %lu KB\n", peak_kb);
    printf("Reason: %s\n", reason);
    printf("==================================\n");
    fflush(stdout);
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s [-bin PATH] [-time SEC] [-ram MB] [-telem] [-kill REASON@SEC] "
            "-- command [args...]\n", prog);
    exit(1);
}

static int to_nonneg(const char *s, int *out)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (*s == '\0' || *end != '\0' || v < 0 || v > 1000000)
        return 0;
    *out = (int)v;
    return 1;
}

static int parse_reason(const char *name, enum kill_reason *out)
{
    static const struct { const char *name; enum kill_reason r; } names[] = {
        { "CANCEL", KILL_CANCEL }, { "PREEMPT", KILL_PREEMPT },
        { "MIGRATE", KILL_MIGRATE }, { "TIMEOUT", KILL_TIMEOUT },
        { "OOM", KILL_OOM }, { "DISCONNECT", KILL_DISCONNECT },
    };
    for (size_t k = 0; k < sizeof(names) / sizeof(names[0]); k++)
        if (strcmp(name, names[k].name) == 0) {
            *out = names[k].r;
            return 1;
        }
    return 0;
}

static long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

int main(int argc, char *argv[])
{
    struct job_spec spec;
    memset(&spec, 0, sizeof(spec));
    spec.id = 1;

    int telem = 0, kill_after_s = -1;
    enum kill_reason kill_reason = KILL_CANCEL;
    char kill_name[32] = "";

    int k = 1;
    for (; k < argc && strcmp(argv[k], "--") != 0; k++) {
        const char *opt = argv[k];
        const char *val = k + 1 < argc ? argv[k + 1] : NULL;
        if (strcmp(opt, "-telem") == 0) {
            telem = 1;
            continue;
        }
        if (val == NULL)
            usage(argv[0]);
        k++;
        if (strcmp(opt, "-bin") == 0) {
            spec.binary_path = val;
        } else if (strcmp(opt, "-time") == 0) {
            if (!to_nonneg(val, &spec.time_s)) usage(argv[0]);
        } else if (strcmp(opt, "-ram") == 0) {
            if (!to_nonneg(val, &spec.ram_mb)) usage(argv[0]);
        } else if (strcmp(opt, "-kill") == 0) {
            const char *at = strchr(val, '@');
            if (at == NULL || (size_t)(at - val) >= sizeof(kill_name)) usage(argv[0]);
            snprintf(kill_name, sizeof(kill_name), "%.*s", (int)(at - val), val);
            if (!parse_reason(kill_name, &kill_reason) || !to_nonneg(at + 1, &kill_after_s))
                usage(argv[0]);
        } else {
            usage(argv[0]);
        }
    }
    if (k + 1 >= argc)   /* no "--", or nothing after it */
        usage(argv[0]);

    int arg_count = argc - (k + 1);
    if (arg_count >= EXEC_MAX_ARGS) {
        fprintf(stderr, "Too many arguments\n");
        return 1;
    }
    for (int i = 0; i < arg_count; i++)
        spec.argv[i] = argv[k + 1 + i];
    spec.argv[arg_count] = NULL;

    exec_init(on_output, on_done);
    if (exec_start(&spec) != 0) {
        fprintf(stderr, "Could not start job\n");
        return 1;
    }
    printf("Waiting for job to finish...\n");
    fflush(stdout);

    long start = now_ms(), last_tick = 0;
    int kill_sent = 0;
    while (exec_active_count() > 0) {
        exec_on_sigchld();   /* no SIGCHLD handler here: reap by polling */

        long t = now_ms();
        if (!kill_sent && kill_after_s >= 0 && t - start >= kill_after_s * 1000L) {
            printf("[DRIVER] Sending kill (%s) to job %d\n", kill_name, spec.id);
            exec_kill(spec.id, kill_reason);
            kill_sent = 1;
        }
        if (t - last_tick >= OSN_OUTPUT_POLL_MS) {
            last_tick = t;
            exec_tick();
            if (telem) {
                struct job_telem tel[16];
                int n = exec_telemetry(tel, 16);
                for (int i = 0; i < n; i++)
                    printf("TELEM job %d: rss=%llu KB peak=%llu KB faults=%llu cpu=%llu ms\n",
                           tel[i].job_id,
                           (unsigned long long)tel[i].rss_kb,
                           (unsigned long long)tel[i].peak_kb,
                           (unsigned long long)tel[i].faults,
                           (unsigned long long)tel[i].cpu_ms);
                fflush(stdout);
            }
        }

        struct timespec delay = { .tv_sec = 0, .tv_nsec = 50 * 1000000L };
        nanosleep(&delay, NULL);
    }
    return 0;
}
