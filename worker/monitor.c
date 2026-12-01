#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "monitor.h"

#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __linux__

/*
 * /proc/<pid>/stat has a parenthesized command name that may contain spaces
 * and ')' characters.  Parsing must therefore begin after the final ')'.
 * Field numbers below are the kernel's 1-based proc(5) field numbers.
 */
static int parse_u64(const char *text, uint64_t *value)
{
    char *end = NULL;
    unsigned long long parsed;

    if (text == NULL || value == NULL || *text == '\0' || *text == '-')
        return -1;

    errno = 0;
    parsed = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0')
        return -1;

    *value = (uint64_t)parsed;
    return 0;
}

static int parse_i64(const char *text, int64_t *value)
{
    char *end = NULL;
    long long parsed;

    if (text == NULL || value == NULL || *text == '\0')
        return -1;

    errno = 0;
    parsed = strtoll(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0')
        return -1;

    *value = (int64_t)parsed;
    return 0;
}

static int sample_linux(pid_t pid, struct monitor_sample *out)
{
    char path[64];
    char line[4096];
    FILE *fp = NULL;
    char *close_paren;
    char *save = NULL;
    char *token;
    int field = 3;
    int have_minflt = 0, have_majflt = 0;
    int have_utime = 0, have_stime = 0, have_stat_rss = 0;
    uint64_t minflt = 0, majflt = 0, utime = 0, stime = 0;
    int64_t stat_rss_pages = 0;
    uint64_t rss_pages = 0;
    long page_size;
    long clock_ticks;

    page_size = sysconf(_SC_PAGESIZE);
    clock_ticks = sysconf(_SC_CLK_TCK);
    if (page_size <= 0 || clock_ticks <= 0) {
        errno = EINVAL;
        return -1;
    }

    if (snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid) >=
        (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    fp = fopen(path, "r");
    if (fp == NULL)
        return -1;
    if (fgets(line, sizeof(line), fp) == NULL) {
        int saved_errno = ferror(fp) ? errno : EIO;
        fclose(fp);
        errno = saved_errno;
        return -1;
    }
    fclose(fp);

    close_paren = strrchr(line, ')');
    if (close_paren == NULL || close_paren[1] != ' ') {
        errno = EPROTO;
        return -1;
    }

    token = strtok_r(close_paren + 2, " ", &save);
    while (token != NULL) {
        uint64_t parsed_u64;
        int64_t parsed_i64;

        switch (field) {
        case 10: /* minflt */
            if (parse_u64(token, &parsed_u64) < 0)
                goto malformed_stat;
            minflt = parsed_u64;
            have_minflt = 1;
            break;
        case 12: /* majflt */
            if (parse_u64(token, &parsed_u64) < 0)
                goto malformed_stat;
            majflt = parsed_u64;
            have_majflt = 1;
            break;
        case 14: /* utime, clock ticks */
            if (parse_u64(token, &parsed_u64) < 0)
                goto malformed_stat;
            utime = parsed_u64;
            have_utime = 1;
            break;
        case 15: /* stime, clock ticks */
            if (parse_u64(token, &parsed_u64) < 0)
                goto malformed_stat;
            stime = parsed_u64;
            have_stime = 1;
            break;
        case 24: /* rss, pages; statm below is the preferred source */
            if (parse_i64(token, &parsed_i64) < 0)
                goto malformed_stat;
            stat_rss_pages = parsed_i64;
            have_stat_rss = 1;
            break;
        default:
            break;
        }

        field++;
        token = strtok_r(NULL, " ", &save);
    }

    if (!have_minflt || !have_majflt || !have_utime || !have_stime)
        goto malformed_stat;

    if (have_stat_rss && stat_rss_pages > 0)
        rss_pages = (uint64_t)stat_rss_pages;

    /* statm's second value is resident pages and is the preferred RSS source. */
    if (snprintf(path, sizeof(path), "/proc/%ld/statm", (long)pid) >=
        (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    fp = fopen(path, "r");
    if (fp != NULL) {
        unsigned long long total_pages = 0;
        unsigned long long resident_pages = 0;
        if (fscanf(fp, "%llu %llu", &total_pages, &resident_pages) == 2)
            rss_pages = (uint64_t)resident_pages;
        fclose(fp);
    }

    out->rss_kb = (rss_pages * (uint64_t)page_size) / 1024U;
    out->faults = minflt + majflt;
    {
        uint64_t total_ticks = utime + stime;
        uint64_t ticks_per_second = (uint64_t)clock_ticks;
        /* Avoid multiplying the full tick count by 1000 before division. */
        out->cpu_ms = (total_ticks / ticks_per_second) * 1000U +
                      ((total_ticks % ticks_per_second) * 1000U) /
                          ticks_per_second;
    }
    return 0;

malformed_stat:
    errno = EPROTO;
    return -1;
}
#endif /* __linux__ */

#ifdef __APPLE__
#include <libproc.h>
#include <mach/kern_return.h>
#include <mach/mach_time.h>

static int sample_macos(pid_t pid, struct monitor_sample *out)
{
    struct proc_taskinfo info;
    mach_timebase_info_data_t timebase;
    uint64_t cpu_ticks;
    uint64_t nanoseconds;
    int received;

    memset(&info, 0, sizeof(info));
    received = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &info, sizeof(info));
    if (received != (int)sizeof(info))
        return -1;

    out->rss_kb = (uint64_t)info.pti_resident_size / 1024U;
    out->faults = info.pti_faults > 0 ? (uint64_t)info.pti_faults : 0;

    /* proc_taskinfo CPU counters are mach absolute-time ticks. */
    if (mach_timebase_info(&timebase) != KERN_SUCCESS ||
        timebase.denom == 0) {
        errno = EIO;
        return -1;
    }

    cpu_ticks = (uint64_t)info.pti_total_user +
                (uint64_t)info.pti_total_system;
    nanoseconds = (cpu_ticks / timebase.denom) * timebase.numer +
                  ((cpu_ticks % timebase.denom) * timebase.numer) /
                      timebase.denom;
    out->cpu_ms = nanoseconds / 1000000U;
    return 0;
}
#endif /* __APPLE__ */

int monitor_sample(pid_t pid, struct monitor_sample *out)
{
    if (pid <= 0 || out == NULL) {
        errno = EINVAL;
        return -1;
    }

    memset(out, 0, sizeof(*out));
#ifdef __linux__
    return sample_linux(pid, out);
#elif defined(__APPLE__)
    return sample_macos(pid, out);
#else
    (void)pid;
    errno = ENOTSUP;
    return -1;
#endif
}
