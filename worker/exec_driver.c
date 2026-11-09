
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
}


int main(int argc, char *argv[])
{
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <command> [arguments...]\n",
                argv[0]);
        return 1;
    }

    struct job_spec spec;
    memset(&spec, 0, sizeof(spec));

    spec.id = 1;

    int arg_count = argc - 1;

    if (arg_count >= EXEC_MAX_ARGS) {
        fprintf(stderr, "Too many arguments\n");
        return 1;
    }

    for (int i = 0; i < arg_count; i++) {
        spec.argv[i] = argv[i + 1];
    }

    spec.argv[arg_count] = NULL;

    exec_init(on_output, on_done);

    if (exec_start(&spec) != 0) {
        fprintf(stderr, "Could not start job\n");
        return 1;
    }

    printf("Waiting for job to finish...\n");

    while (exec_active_count() > 0) {
        exec_tick();

        struct job_telem telemetry[16];
        int count = exec_telemetry(telemetry, 16);

        for (int i = 0; i < count; i++) {
            printf(
                "[TELEMETRY] Job %d | RSS: %llu KB | Peak: %llu KB | "
                "Faults: %llu | CPU: %llu ms\n",
                telemetry[i].job_id,
                (unsigned long long)telemetry[i].rss_kb,
                (unsigned long long)telemetry[i].peak_kb,
                (unsigned long long)telemetry[i].faults,
                (unsigned long long)telemetry[i].cpu_ms
            );
        }

        struct timespec delay = {
            .tv_sec = 0,
            .tv_nsec = 100000000
        };

                if (exec_active_count() == 0) {
            break;
        }

        nanosleep(&delay, NULL);
    }

    return 0;
}
