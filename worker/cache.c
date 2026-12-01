#define _DEFAULT_SOURCE
#include "cache.h"
#include "../common/log.h"
#include "../common/sha1.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define MAX_ENTRIES 1024
#define MAX_USES 128

struct entry {
    int       used;
    char      sha1[OSN_SHA1_HEX];
    char      name[OSN_MAX_NAME];
    char      path[1024];
    long long size;
    long long last_used;   // ms; bigger = used more recently
    int       in_use;      // running jobs using it right now
};

static struct entry entries[MAX_ENTRIES];
static struct { int job_id; char sha1[OSN_SHA1_HEX]; } uses[MAX_USES];
static char      dir[512];
static long long limit_bytes;
static long long last_stamp;

const char *cache_dir(void) { return dir; }

// A "now" that always goes up, even for two uses in the same millisecond.
static long long stamp(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    long long t = (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    last_stamp = t > last_stamp ? t : last_stamp + 1;
    return last_stamp;
}

static struct entry *find_entry(const char *sha1) {
    for (int k = 0; k < MAX_ENTRIES; k++)
        if (entries[k].used && strcmp(entries[k].sha1, sha1) == 0) return &entries[k];
    return NULL;
}

static struct entry *new_entry(void) {
    for (int k = 0; k < MAX_ENTRIES; k++)
        if (!entries[k].used) return &entries[k];
    return NULL;
}

// Cache file names look like "<40 hex chars>_<name>".
static int parse_name(const char *file, char *sha1, char *name) {
    if (strlen(file) < 42 || file[40] != '_') return 0;
    for (int k = 0; k < 40; k++)
        if (!isxdigit((unsigned char)file[k])) return 0;
    memcpy(sha1, file, 40);
    sha1[40] = '\0';
    snprintf(name, OSN_MAX_NAME, "%s", file + 41);
    return 1;
}

void cache_init(void) {
    const char *d = getenv("OSN_CACHE_DIR");
    snprintf(dir, sizeof dir, "%s", d && *d ? d : "cache");
    mkdir(dir, 0755);

    const char *mb = getenv("OSN_CACHE_SIZE_MB");
    long v = mb ? strtol(mb, NULL, 10) : 0;
    limit_bytes = (long long)(v > 0 ? v : OSN_CACHE_DEFAULT_MB) * 1024 * 1024;

    // Pick up whatever is already there (e.g. after a restart).
    int n = 0;
    long long total = 0;
    DIR *dp = opendir(dir);
    for (struct dirent *de; dp && (de = readdir(dp)); ) {
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, de->d_name);
        if (strncmp(de->d_name, ".incoming", 9) == 0) { unlink(path); continue; }   // half-received leftovers

        char sha1[OSN_SHA1_HEX], name[OSN_MAX_NAME];
        struct stat st;
        if (!parse_name(de->d_name, sha1, name) || stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        struct entry *e = new_entry();
        if (!e) break;
        e->used = 1;
        snprintf(e->sha1, sizeof e->sha1, "%s", sha1);
        snprintf(e->name, sizeof e->name, "%s", name);
        snprintf(e->path, sizeof e->path, "%s", path);
        e->size = (long long)st.st_size;
        e->last_used = (long long)st.st_mtime * 1000;
        total += e->size;
        n++;
    }
    if (dp) closedir(dp);
    log_line("WORKER", "Cache folder %s: %d program(s), %lld KB of %lld MB limit",
             dir, n, total / 1024, limit_bytes / (1024 * 1024));
}

const char *cache_find(const char *sha1) {
    struct entry *e = find_entry(sha1);
    if (!e) return NULL;
    if (access(e->path, R_OK) != 0) {   // deleted behind our back
        log_line("WORKER", "Cached file %s (sha1 %.8s...) has disappeared", e->name, e->sha1);
        e->used = 0;
        return NULL;
    }
    return e->path;
}

// Delete least recently used files until we fit. Never the file just stored
// (keep_sha1), never one a running job is using.
static int evict(const char *keep_sha1) {
    long long total = 0;
    for (int k = 0; k < MAX_ENTRIES; k++)
        if (entries[k].used) total += entries[k].size;

    int evicted = 0;
    while (total > limit_bytes) {
        struct entry *oldest = NULL;
        for (int k = 0; k < MAX_ENTRIES; k++) {
            struct entry *e = &entries[k];
            if (!e->used || e->in_use || strcmp(e->sha1, keep_sha1) == 0) continue;
            if (!oldest || e->last_used < oldest->last_used) oldest = e;
        }
        if (!oldest) break;   // everything left is protected
        log_line("WORKER", "Cache over limit (%lld KB > %lld KB): evicted %s (sha1 %.8s...)",
                 total / 1024, limit_bytes / 1024, oldest->name, oldest->sha1);
        unlink(oldest->path);
        total -= oldest->size;
        oldest->used = 0;
        evicted = 1;
    }
    return evicted;
}

const char *cache_add(const char *tmp_path, const char *sha1, const char *name, int *evicted) {
    *evicted = 0;
    char got[OSN_SHA1_HEX];
    if (sha1_file(tmp_path, got) != 0 || strcmp(got, sha1) != 0) {
        log_line("WORKER", "Received %s but its hash doesn't match, discarding", name);
        unlink(tmp_path);
        return NULL;
    }

    struct entry *e = find_entry(sha1);
    if (!e) {
        e = new_entry();
        if (!e) { unlink(tmp_path); return NULL; }
        memset(e, 0, sizeof *e);
    }

    char path[1024];
    snprintf(path, sizeof path, "%s/%s_%s", dir, sha1, name);
    if (rename(tmp_path, path) != 0) { unlink(tmp_path); return NULL; }

    struct stat st;
    stat(path, &st);
    e->used = 1;
    snprintf(e->sha1, sizeof e->sha1, "%s", sha1);
    snprintf(e->name, sizeof e->name, "%s", name);
    snprintf(e->path, sizeof e->path, "%s", path);
    e->size = (long long)st.st_size;
    e->last_used = stamp();

    *evicted = evict(sha1);
    return e->path;
}

void cache_use(int job_id, const char *sha1) {
    struct entry *e = find_entry(sha1);
    if (!e) return;
    e->in_use++;
    e->last_used = stamp();
    utimes(e->path, NULL);   // remember it across restarts too
    for (int k = 0; k < MAX_USES; k++)
        if (!uses[k].job_id) {
            uses[k].job_id = job_id;
            snprintf(uses[k].sha1, sizeof uses[k].sha1, "%s", sha1);
            return;
        }
}

void cache_release(int job_id) {
    for (int k = 0; k < MAX_USES; k++) {
        if (uses[k].job_id != job_id) continue;
        struct entry *e = find_entry(uses[k].sha1);
        if (e && e->in_use > 0) e->in_use--;
        uses[k].job_id = 0;
    }
}

int cache_list(struct sha1_hex *out, int max) {
    int n = 0;
    for (int k = 0; k < MAX_ENTRIES && n < max; k++)
        if (entries[k].used) {
            memset(&out[n], 0, sizeof out[n]);
            snprintf(out[n].hex, sizeof out[n].hex, "%s", entries[k].sha1);
            n++;
        }
    return n;
}