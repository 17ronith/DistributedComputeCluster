#ifndef MONITOR_H
#define MONITOR_H

#include <stdint.h>
#include <sys/types.h>

/* Snapshot of the leader process for one running job. */
struct monitor_sample {
    uint64_t rss_kb;   /* current resident memory, in KiB */
    uint64_t faults;   /* minor + major page faults */
    uint64_t cpu_ms;   /* user + system CPU time, in milliseconds */
};

/* Return 0 on success, -1 when the OS cannot provide a complete sample. */
int monitor_sample(pid_t pid, struct monitor_sample *out);

#endif /* MONITOR_H */
