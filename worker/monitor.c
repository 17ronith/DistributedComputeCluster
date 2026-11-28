#include "monitor.h"
#include "exec.h"
#include "../common/log.h"
#include <string.h>
#include <errno.h>
#include <unistd.h>

/* Set feature-test macros for the platform-appropriate headers */
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#ifdef __linux__
#define _GNU_SOURCE
#endif

/* Linux: read from /proc/<pid>/stat for resource usage */
#ifdef __linux__
#include <sys/stat.h>

static int parse_linux_stat(pid_t pid, struct monitor_sample *out)
{
    char path[64];
    char line[1024];

    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);

    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        return -1;
    }

    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }

    fclose(fp);

    /* /proc/<pid>/stat format:
     * Field 1: pid
     * Field 2: comm (between '(' and ')', may contain spaces)
     * Field 3: state
     * Fields after the process name:
     * Field 14: utime (clock ticks)
     * Field 15: stime (clock ticks)
     * Field 24: rss (in pages)
     * After the process name (which is inside parentheses),
     * the remaining space-separated fields start after the last ')'.
     */

    /* Find the last ')' to locate where the numeric fields start */
    char *end = strrchr(line, ')');
    if (end == NULL) {
        return -1;
    }

    /* Point past the ')' and following space */
    char *fields = end + 2;

    /* Parse the numeric fields we need:
     * field 10 = minflt, field 12 = majflt,
     * field 14 = utime, field 15 = stime,
     * field 24 = rss (pages)
     */
    char *saveptr;
    char *token = strtok_r(fields, " ", &saveptr);

    unsigned long long minflt = 0;
    unsigned long long majflt = 0;
    unsigned long long utime_ticks = 0;
    unsigned long long stime_ticks = 0;
    long long rss_pages = 0;
    int field_num = 3; /* starting after pid and comm */

    while (token != NULL) {
        unsigned long long val = strtoull(token, NULL, 10);

        if (field_num == 10) minflt = val;
        if (field_num == 12) majflt = val;
        if (field_num == 14) utime_ticks = val;
        if (field_num == 15) stime_ticks = val;
        if (field_num == 24) rss_pages = (long long)val;

        field_num++;
        token = strtok_r(NULL, " ", &saveptr);
    }

    long page_size = sysconf(_SC_PAGESIZE);
    if (page_size > 0) {
        out->rss_kb = (uint64_t)rss_pages * (uint64_t)page_size / 1024;
    } else {
        out->rss_kb = (uint64_t)rss_pages;
    }

    out->faults = minflt + majflt;

    long ticks_per_second = sysconf(_SC_CLK_TCK);
    if (ticks_per_second > 0) {
        out->cpu_ms = (utime_ticks + stime_ticks) * 1000 / ticks_per_second;
    } else {
        out->cpu_ms = 0;
    }

    return 0;
}
#endif /* __linux__ */

/* macOS: use proc_pidinfo with PROC_PIDTASKINFO */
#ifdef __APPLE__
#include <libproc.h>
#include <mach/mach_time.h>

static int parse_macos_pidinfo(pid_t pid, struct monitor_sample *out)
{
    struct proc_taskinfo info;
    int result = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, sizeof(info));
    if (result != sizeof(info)) {
        return -1;
    }

    /* pti_resident_size is resident size in bytes on macOS */
    out->rss_kb = (uint64_t)info.pti_resident_size;

    /* faults: page faults */
    out->faults = (uint64_t)info.pti_faults;

    /* CPU time: total_user + total_system in mach time units → ms */
    uint64_t total_ticks = (uint64_t)info.pti_total_user + (uint64_t)info.pti_total_system;

    mach_timebase_info_data_t timebase;
    if (mach_timebase_info(&timebase) == KERN_SUCCESS &&
        timebase.denom != 0) {
        out->cpu_ms = (uint64_t)(
            (long double)total_ticks *
            timebase.numer /
            timebase.denom /
            1000000.0L
        );
    } else {
        out->cpu_ms = 0;
    }

    return 0;
}
#endif /* __APPLE__ */

/* Public interface: choose the right implementation for the platform */
int monitor_sample(pid_t pid, struct monitor_sample *out)
{
    if (out == NULL) {
        return -1;
    }

    memset(out, 0, sizeof(*out));

#ifdef __APPLE__
    return parse_macos_pidinfo(pid, out);
#endif

#ifdef __linux__
    return parse_linux_stat(pid, out);
#endif

    /* If compiled without a supported platform, fail */
    (void)pid;
    return -1;
}