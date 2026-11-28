#ifndef MONITOR_H
#define MONITOR_H

#include <stdint.h>
#include <sys/types.h>

/* Sample returned by monitor_sample() */
struct monitor_sample {
    uint64_t rss_kb;    /* current RSS in KB (Linux) / bytes (macOS) */
    uint64_t peak_kb;   /* peak RSS ever in KB / bytes */
    uint64_t faults;    /* page faults */
    uint64_t cpu_ms;    /* CPU time in ms */
};

#ifdef __linux__
/* Linux: sample from /proc */
int monitor_sample(pid_t pid, struct monitor_sample *out);
#endif

#ifdef __APPLE__
/* macOS: sample from proc_pidinfo */
int monitor_sample(pid_t pid, struct monitor_sample *out);
#endif

#endif /* MONITOR_H */