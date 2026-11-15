#define _XOPEN_SOURCE 700   
#define _DEFAULT_SOURCE
#include "transfer.h"

#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char     dir[64];
static char     path[256];
static int      fd = -1;
static uint64_t expected, received;
static int      failed;
static unsigned counter;

int transfer_begin(const struct msg_file_begin *fb) {
    if (!dir[0]) {
        snprintf(dir, sizeof dir, "/tmp/osn_worker_%d", (int)getpid());
        mkdir(dir, 0755);
    }
    if (fd >= 0) close(fd);   // an unfinished earlier transfer: throw it away

    // Only accept a plain file name, so the scheduler can't write outside our folder
    char name[OSN_MAX_NAME];
    snprintf(name, sizeof name, "%.*s", (int)sizeof fb->name, fb->name);
    if (!name[0] || strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        fd = -1;
        failed = 1;
        return -1;
    }

    // A counter in front keeps two jobs' "prog" files apart.
    snprintf(path, sizeof path, "%s/%u_%.160s", dir, ++counter, name);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    expected = fb->size;
    received = 0;
    failed = (fd < 0);
    return failed ? -1 : 0;
}

int transfer_chunk(const char *data, size_t n) {
    if (fd < 0 || failed) return -1;
    if (write(fd, data, n) != (ssize_t)n) { failed = 1; return -1; }
    received += n;
    return 0;
}

const char *transfer_end(void) {
    if (fd >= 0) close(fd);
    fd = -1;
    if (failed || received != expected) {
        if (path[0]) unlink(path);
        return NULL;
    }
    return path;
}

static int rm_entry(const char *p, const struct stat *sb, int flag, struct FTW *ftw) {
    (void)sb; (void)flag; (void)ftw;
    return remove(p);
}

void transfer_cleanup(void) {
    if (dir[0]) nftw(dir, rm_entry, 16, FTW_DEPTH | FTW_PHYS);
}