#include "monitor.h"

#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#include <libproc.h>
#include <mach/mach_time.h>
#include <string.h>

int monitor_sample(pid_t pid, struct monitor_sample *out)
{
    if (out == NULL || pid <= 0) {
        return -1;
    }

    struct proc_taskinfo info;
    int result = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, sizeof(info));
    if (result != sizeof(info)) {
        return -1;
    }

    /* pti_resident_size is resident size in bytes on macOS → convert to KB */
    out->rss_kb = (uint64_t)info.pti_resident_size / 1024;
    out->faults = (uint64_t)info.pti_faults;

    /* CPU time: total_user + total_system in mach time units → ms */
    uint64_t total_ticks = (uint64_t)info.pti_total_user + (uint64_t)info.pti_total_system;
    mach_timebase_info_data_t timebase;
    if (mach_timebase_info(&timebase) == KERN_SUCCESS && timebase.denom != 0) {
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

#elif defined(__linux__)
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int monitor_sample(pid_t pid, struct monitor_sample *out)
{
    if (out == NULL || pid <= 0) {
        return -1;
    }

    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE *fp = fopen(path, "r");
    if (fp == NULL) {
        return -1;
    }

    char line[2048];
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return -1;
    }
    fclose(fp);

    /* Find the last ')' to locate where the numeric fields start */
    char *end = strrchr(line, ')');
    if (end == NULL) {
        return -1;
    }

    /* Fields after ')' start with field 3 (state) */
    char *fields = end + 2;
    char *saveptr;
    char *token = strtok_r(fields, " ", &saveptr);

    unsigned long long minflt = 0;
    unsigned long long majflt = 0;
    unsigned long long utime_ticks = 0;
    unsigned long long stime_ticks = 0;
    int field_num = 3;

    while (token != NULL) {
        unsigned long long val = strtoull(token, NULL, 10);
        if (field_num == 10) minflt = val;
        if (field_num == 12) majflt = val;
        if (field_num == 14) utime_ticks = val;
        if (field_num == 15) stime_ticks = val;

        field_num++;
        token = strtok_r(NULL, " ", &saveptr);
    }

    out->faults = minflt + majflt;

    long ticks_per_second = sysconf(_SC_CLK_TCK);
    if (ticks_per_second > 0) {
        out->cpu_ms = (utime_ticks + stime_ticks) * 1000 / ticks_per_second;
    } else {
        out->cpu_ms = 0;
    }

    /* RSS from /proc/<pid>/statm: field 2 (resident pages) * page_size / 1024 */
    snprintf(path, sizeof(path), "/proc/%d/statm", (int)pid);
    FILE *fpm = fopen(path, "r");
    if (fpm != NULL) {
        unsigned long long size_pages = 0, resident_pages = 0;
        if (fscanf(fpm, "%llu %llu", &size_pages, &resident_pages) == 2) {
            long page_size = sysconf(_SC_PAGESIZE);
            if (page_size > 0) {
                out->rss_kb = (uint64_t)resident_pages * (uint64_t)page_size / 1024;
            } else {
                out->rss_kb = (uint64_t)resident_pages * 4;
            }
        }
        fclose(fpm);
    }

    return 0;
}

#else
#error "Unsupported platform for monitor"
#endif