// Checkpoints, worker side (section 14). Every 500 ms we stat() each running
// job's $OSN_CHECKPOINT_DIR/state; when it changes we read it and pass it on.
// Jobs write a temp file and rename() it, so the inode changes every time too.
#include "ckpt_poll.h"
#include "exec.h"
#include "log.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_TRACKED   128
#define CKPT_MAX_SEND (256 * 1024)   // the scheduler refuses bigger ones anyway

struct seen {
    int    id;                       // 0 = free slot
    ino_t  ino;
    off_t  size;
    time_t mtime, ctime;
};

struct pending {
    int    id;                       // 0 = free slot
    char  *data;
    size_t len;
};

static struct seen    seen[MAX_TRACKED];
static struct pending pend[MAX_TRACKED];
static void (*send_fn)(int, const char *, size_t);

void ckpt_init(void (*send)(int id, const char *data, size_t len)) { send_fn = send; }

static struct seen *seen_slot(int id, int create) {
    struct seen *free_slot = NULL;
    for (int k = 0; k < MAX_TRACKED; k++) {
        if (seen[k].id == id) return &seen[k];
        if (!seen[k].id && !free_slot) free_slot = &seen[k];
    }
    if (!create || !free_slot) return NULL;
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->id = id;
    return free_slot;
}

static int state_path(int id, char *buf, size_t cap) {
    char dir[256];
    exec_checkpoint_dir(id, dir, sizeof dir);
    int n = snprintf(buf, cap, "%s/%s", dir, OSN_CHECKPOINT_FILE);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

// 1 = the file changed since we last looked (and *st describes it now).
static int changed(int id, struct stat *st, int remember) {
    char path[320];
    if (state_path(id, path, sizeof path) < 0 || lstat(path, st) != 0 || !S_ISREG(st->st_mode))
        return 0;
    struct seen *s = seen_slot(id, 1);
    if (!s) return 0;
    int diff = s->ino != st->st_ino || s->size != st->st_size ||
               s->mtime != st->st_mtime || s->ctime != st->st_ctime;
    if (remember) {
        s->ino = st->st_ino;
        s->size = st->st_size;
        s->mtime = st->st_mtime;
        s->ctime = st->st_ctime;
    }
    return diff;
}

void ckpt_baseline(int id) {
    struct stat st;
    changed(id, &st, 1);
}

void ckpt_poll(int id) {
    struct stat st;
    if (!changed(id, &st, 1) || !send_fn) return;
    if (st.st_size > CKPT_MAX_SEND) {
        log_line("WORKER", "Job %d checkpoint is %lld bytes, too big to send (limit %d)",
                 id, (long long)st.st_size, CKPT_MAX_SEND);
        return;
    }

    char path[320];
    if (state_path(id, path, sizeof path) < 0) return;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return;   // replaced between stat and open: next tick sees the new one
    char *data = malloc((size_t)st.st_size + 1);
    ssize_t got = data ? read(fd, data, (size_t)st.st_size) : -1;
    close(fd);
    if (got >= 0) {
        log_line("WORKER", "Job %d wrote a new checkpoint (%zd bytes), sending it to the scheduler", id, got);
        send_fn(id, data, (size_t)got);
    }
    free(data);
}

void ckpt_poll_all(void) {
    struct job_telem t[MAX_TRACKED];
    int n = exec_telemetry(t, MAX_TRACKED);   // one entry per running job
    for (int k = 0; k < n; k++) ckpt_poll(t[k].job_id);
}

void ckpt_forget(int id) {
    struct seen *s = seen_slot(id, 0);
    if (s) s->id = 0;
}

static struct pending *pend_slot(int id) {
    for (int k = 0; k < MAX_TRACKED; k++)
        if (pend[k].id == id) return &pend[k];
    return NULL;
}

void ckpt_restore_save(int id, const char *data, size_t len) {
    ckpt_restore_drop(id);   // a newer one replaces an unused older one
    struct pending *p = pend_slot(0);
    char *copy = malloc(len ? len : 1);
    if (!p || !copy) {
        free(copy);
        log_line("WORKER", "Job %d: no room to keep its checkpoint, it will start over", id);
        return;
    }
    memcpy(copy, data, len);
    p->id = id;
    p->data = copy;
    p->len = len;
}

const char *ckpt_restore_get(int id, size_t *len) {
    struct pending *p = pend_slot(id);
    if (!p) return NULL;
    *len = p->len;
    return p->data;
}

void ckpt_restore_drop(int id) {
    struct pending *p = pend_slot(id);
    if (!p) return;
    free(p->data);
    memset(p, 0, sizeof *p);
}
