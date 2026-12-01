#include "transfer.h"
#include "cache.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static char     path[1024];
static int      fd = -1;
static uint64_t expected, received;
static int      failed;
static unsigned counter;

int transfer_begin(const struct msg_file_begin *fb) {
    if (fd >= 0) { close(fd); unlink(path); }   // an unfinished earlier transfer

    // Only accept a plain file name, so the scheduler can't write outside our folder.
    char name[OSN_MAX_NAME];
    snprintf(name, sizeof name, "%.*s", (int)sizeof fb->name, fb->name);
    if (!name[0] || strchr(name, '/') || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        fd = -1;
        failed = 1;
        return -1;
    }

    // ".incoming" files are half-received; cache_init() clears any left over
    snprintf(path, sizeof path, "%s/.incoming_%d_%u", cache_dir(), (int)getpid(), ++counter);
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

void transfer_cleanup(void) {
    if (fd >= 0) { close(fd); unlink(path); fd = -1; }
}