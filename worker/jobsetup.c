#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif

#include "jobsetup.h"
#include "../common/log.h"

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/resource.h>
#include <unistd.h>

static uid_t chown_job_uid;
static gid_t chown_job_gid;

int get_job_dir(int id, char *buf, size_t cap)
{
    if (id <= 0 || buf == NULL || cap == 0) {
        errno = EINVAL;
        return -1;
    }

    int n = snprintf(buf, cap, OSN_JOB_DIR_FMT, id);
    if (n < 0 || (size_t)n >= cap) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

/*
 * exec_start() removes stale state first, so EEXIST is an error.  This avoids
 * accepting a path planted by another process (in particular, a symlink).
 */
int create_job_dirs(int id)
{
    char job_dir[JOBSETUP_PATH_CAP];
    char checkpoint_dir[JOBSETUP_PATH_CAP];
    struct stat st;
    int n;

    if (get_job_dir(id, job_dir, sizeof(job_dir)) < 0)
        return -1;

    n = snprintf(checkpoint_dir, sizeof(checkpoint_dir), "%s/%s",
                 job_dir, OSN_CHECKPOINT_SUBDIR);
    if (n < 0 || (size_t)n >= sizeof(checkpoint_dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    if (mkdir(job_dir, 0700) < 0) {
        log_line("WORKER", "mkdir %s failed: %s", job_dir, strerror(errno));
        return -1;
    }
    if (lstat(job_dir, &st) < 0) {
        log_line("WORKER", "lstat %s failed: %s", job_dir, strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode) || st.st_uid != geteuid()) {
        errno = EACCES;
        log_line("WORKER", "New job path failed ownership/type checks: %s", job_dir);
        return -1;
    }
    if (chmod(job_dir, 0700) < 0) {
        log_line("WORKER", "chmod %s failed: %s", job_dir, strerror(errno));
        return -1;
    }

    if (mkdir(checkpoint_dir, 0700) < 0) {
        log_line("WORKER", "mkdir %s failed: %s", checkpoint_dir, strerror(errno));
        return -1;
    }
    if (lstat(checkpoint_dir, &st) < 0) {
        log_line("WORKER", "lstat %s failed: %s", checkpoint_dir, strerror(errno));
        return -1;
    }
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode) || st.st_uid != geteuid()) {
        errno = EACCES;
        log_line("WORKER", "New checkpoint path failed ownership/type checks: %s",
                 checkpoint_dir);
        return -1;
    }
    if (chmod(checkpoint_dir, 0700) < 0) {
        log_line("WORKER", "chmod %s failed: %s", checkpoint_dir, strerror(errno));
        return -1;
    }

    log_line("WORKER", "Created private job directory: %s", job_dir);
    return 0;
}

/* Copy an already-open regular source file into the current job directory. */
static int copy_fd_into_job(int source_fd, const char *destination_name)
{
    int out = -1;
    int rc = -1;
    int saved_errno = 0;
    char buffer[16384];

    int target_flags = O_WRONLY | O_CREAT | O_EXCL;
#ifdef O_CLOEXEC
    target_flags |= O_CLOEXEC;
#endif
    out = open(destination_name, target_flags, 0700);
    if (out < 0)
        return -1;

    for (;;) {
        ssize_t nr = read(source_fd, buffer, sizeof(buffer));
        if (nr == 0)
            break;
        if (nr < 0) {
            if (errno == EINTR)
                continue;
            saved_errno = errno;
            goto done;
        }

        size_t offset = 0;
        while (offset < (size_t)nr) {
            ssize_t nw = write(out, buffer + offset, (size_t)nr - offset);
            if (nw < 0 && errno == EINTR)
                continue;
            if (nw <= 0) {
                saved_errno = (nw == 0) ? EIO : errno;
                goto done;
            }
            offset += (size_t)nw;
        }
    }

    if (fchmod(out, 0755) < 0) {
        saved_errno = errno;
        goto done;
    }
    rc = 0;

done:
    if (close(out) < 0 && rc == 0) {
        rc = -1;
        saved_errno = errno;
    }
    if (rc < 0) {
        if (saved_errno == 0)
            saved_errno = EIO;
        (void)unlink(destination_name);
        errno = saved_errno;
    }
    return rc;
}

static int chown_job_entry(const char *path, const struct stat *st,
                           int type, struct FTW *ftw)
{
    (void)st;
    (void)type;
    (void)ftw;
    /* lchown() changes a symlink itself instead of following its target. */
    return lchown(path, chown_job_uid, chown_job_gid);
}

static int chown_job_tree(const char *job_dir, uid_t uid, gid_t gid)
{
    chown_job_uid = uid;
    chown_job_gid = gid;
    return nftw(job_dir, chown_job_entry, 16, FTW_PHYS | FTW_DEPTH);
}

static int set_job_limits(const struct job_spec *s)
{
    struct rlimit rl;

    if (s->ram_mb < 0 || s->time_s < 0) {
        errno = EINVAL;
        return -1;
    }

    /* CPU time limit (in seconds). */
    if (s->time_s > 0) {
        /*
         * The soft limit delivers SIGXCPU, which diag.c reports as a timeout.
         * Keep the hard limit one CPU-second higher so the worker's own
         * wall-clock timeout check can record KILL_TIMEOUT if a job catches
         * or ignores SIGXCPU before the kernel's hard limit is reached.
         */
        rl.rlim_cur = (rlim_t)s->time_s;
        rl.rlim_max = rl.rlim_cur;
        if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < (rlim_t)-1)
            rl.rlim_max++;
        if (setrlimit(RLIMIT_CPU, &rl) < 0) {
            log_line("WORKER", "RLIMIT_CPU for job %d failed: %s",
                     s->id, strerror(errno));
            return -1;
        }
    }

    /* RLIMIT_AS is enforced on Linux; macOS uses RSS monitoring instead. */
#ifdef __linux__
    if (s->ram_mb > 0) {
        const rlim_t bytes_per_mb = (rlim_t)1024 * 1024;
        if ((rlim_t)s->ram_mb > (rlim_t)-1 / bytes_per_mb) {
            errno = EOVERFLOW;
            return -1;
        }
        rl.rlim_cur = (rlim_t)s->ram_mb * bytes_per_mb;
        rl.rlim_max = rl.rlim_cur;
        if (setrlimit(RLIMIT_AS, &rl) < 0) {
            log_line("WORKER", "RLIMIT_AS for job %d failed: %s",
                     s->id, strerror(errno));
            return -1;
        }
    }
#endif

#ifdef RLIMIT_NPROC
    rl.rlim_cur = (rlim_t)OSN_NPROC_LIMIT;
    rl.rlim_max = rl.rlim_cur;
    if (setrlimit(RLIMIT_NPROC, &rl) < 0) {
        log_line("WORKER", "RLIMIT_NPROC for job %d failed: %s",
                 s->id, strerror(errno));
        return -1;
    }
#endif

#ifdef RLIMIT_CORE
    rl.rlim_cur = 0;
    rl.rlim_max = 0;
    if (setrlimit(RLIMIT_CORE, &rl) < 0) {
        log_line("WORKER", "RLIMIT_CORE for job %d failed: %s",
                 s->id, strerror(errno));
        return -1;
    }
#endif

    return 0;
}

int jobsetup_child(const struct job_spec *s, char *exec_path, size_t exec_path_cap)
{
    char job_dir[JOBSETUP_PATH_CAP];
    char checkpoint_dir[JOBSETUP_PATH_CAP];
    char binary_name[NAME_MAX + 1];
    struct stat source_st;
    struct passwd *nobody = NULL;
    uid_t nobody_uid = (uid_t)-1;
    gid_t nobody_gid = (gid_t)-1;
    int source_fd = -1;
    int running_as_root;
    int n;

    if (s == NULL || exec_path == NULL || exec_path_cap == 0 ||
        s->id <= 0 || s->argv[0] == NULL || s->argv[0][0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    running_as_root = (geteuid() == 0);
    if (get_job_dir(s->id, job_dir, sizeof(job_dir)) < 0)
        return -1;

    n = snprintf(checkpoint_dir, sizeof(checkpoint_dir), "%s/%s",
                 job_dir, OSN_CHECKPOINT_SUBDIR);
    if (n < 0 || (size_t)n >= sizeof(checkpoint_dir)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    /* Open the source before chdir, but perform the copy after chdir. */
    binary_name[0] = '\0';
    if (s->binary_path != NULL) {
        const char *base = strrchr(s->binary_path, '/');
        base = base ? base + 1 : s->binary_path;
        if (*base == '\0' || strcmp(base, ".") == 0 || strcmp(base, "..") == 0 ||
            strlen(base) > NAME_MAX) {
            errno = EINVAL;
            return -1;
        }
        snprintf(binary_name, sizeof(binary_name), "%s", base);

        int source_flags = O_RDONLY;
#ifdef O_CLOEXEC
        source_flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
        source_flags |= O_NOFOLLOW;
#endif
        source_fd = open(s->binary_path, source_flags);
        if (source_fd < 0) {
            log_line("WORKER", "Opening binary for job %d failed: %s",
                     s->id, strerror(errno));
            return -1;
        }
        if (fstat(source_fd, &source_st) < 0) {
            int saved_errno = errno;
            close(source_fd);
            errno = saved_errno;
            log_line("WORKER", "Could not inspect binary for job %d: %s",
                     s->id, strerror(errno));
            return -1;
        }
        if (!S_ISREG(source_st.st_mode)) {
            close(source_fd);
            errno = EINVAL;
            log_line("WORKER", "Binary for job %d is not a regular file", s->id);
            return -1;
        }
    }

    /* Step 1: enter the per-job directory, then copy the uploaded binary. */
    if (chdir(job_dir) < 0) {
        int saved_errno = errno;
        if (source_fd >= 0)
            close(source_fd);
        errno = saved_errno;
        log_line("WORKER", "chdir for job %d failed: %s", s->id, strerror(errno));
        return -1;
    }

    if (source_fd >= 0) {
        if (copy_fd_into_job(source_fd, binary_name) < 0) {
            int saved_errno = errno;
            close(source_fd);
            errno = saved_errno;
            log_line("WORKER", "Copying binary for job %d failed: %s",
                     s->id, strerror(errno));
            return -1;
        }
        close(source_fd);
    }

    /* Step 1 continued: chown the whole job tree before dropping privileges. */
    if (running_as_root) {
        nobody = getpwnam("nobody");
        if (nobody == NULL) {
            errno = ENOENT;
            log_line("WORKER", "Could not find the nobody account for job %d", s->id);
            return -1;
        }
        nobody_uid = nobody->pw_uid;
        nobody_gid = nobody->pw_gid;

        if (chown_job_tree(job_dir, nobody_uid, nobody_gid) < 0) {
            log_line("WORKER", "Changing ownership of job %d failed: %s",
                     s->id, strerror(errno));
            return -1;
        }
    }

    if (setenv("OSN_CHECKPOINT_DIR", checkpoint_dir, 1) < 0) {
        log_line("WORKER", "Setting checkpoint environment for job %d failed: %s",
                 s->id, strerror(errno));
        return -1;
    }

    /* Step 2: clear supplementary groups, then setgid() before setuid(). */
    if (running_as_root) {
        if (setgroups(0, NULL) < 0) {
            log_line("WORKER", "setgroups for job %d failed: %s",
                     s->id, strerror(errno));
            return -1;
        }
        if (setgid(nobody_gid) < 0) {
            log_line("WORKER", "setgid for job %d failed: %s",
                     s->id, strerror(errno));
            return -1;
        }
        if (setuid(nobody_uid) < 0) {
            log_line("WORKER", "setuid for job %d failed: %s",
                     s->id, strerror(errno));
            return -1;
        }
        if (geteuid() == 0 || getuid() == 0) {
            errno = EPERM;
            log_line("WORKER", "Job %d still has root credentials after setuid", s->id);
            return -1;
        }
    }

    /* Steps 3-5: set CPU, address-space, and process-count limits. */
    if (set_job_limits(s) < 0)
        return -1;

    if (s->binary_path != NULL)
        n = snprintf(exec_path, exec_path_cap, "%s/%s", job_dir, binary_name);
    else
        n = snprintf(exec_path, exec_path_cap, "%s", s->argv[0]);
    if (n < 0 || (size_t)n >= exec_path_cap) {
        errno = ENAMETOOLONG;
        return -1;
    }

    return 0;
}

void jobsetup_init(void)
{
    if (geteuid() != 0) {
        /* One warning for the worker process, not one per job. */
        log_line("WORKER",
                 "WARNING: worker is not root; jobs will run without chown or privilege dropping");
    }
    log_line("WORKER", "Job setup system initialized");
}

static int remove_tree_entry(const char *path, const struct stat *st,
                             int type, struct FTW *ftw)
{
    (void)st;
    (void)type;
    (void)ftw;
    return remove(path);
}

void jobsetup_cleanup(int id)
{
    char job_dir[JOBSETUP_PATH_CAP];
    char checkpoint_dir[JOBSETUP_PATH_CAP];
    struct stat st;
    int n;

    if (get_job_dir(id, job_dir, sizeof(job_dir)) < 0)
        return;

    /*
     * /tmp is shared.  Do not chmod or recursively remove a path another
     * local user planted with the predictable job-directory name.  A root
     * worker may clean its own old directory or one previously chowned to
     * nobody; an unprivileged worker may clean only its own directory.
     */
    if (lstat(job_dir, &st) < 0) {
        if (errno != ENOENT)
            log_line("WORKER", "Could not inspect job %d directory for cleanup: %s",
                     id, strerror(errno));
        return;
    }
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        if (st.st_uid != geteuid()) {
            log_line("WORKER", "Refusing to remove unowned job path for job %d", id);
            return;
        }
        /* A symlink owned by this worker is safe to unlink without following. */
    } else {
        int owner_ok = (st.st_uid == geteuid());
        if (!owner_ok && geteuid() == 0) {
            struct passwd *nobody = getpwnam("nobody");
            owner_ok = (nobody != NULL && st.st_uid == nobody->pw_uid);
        }
        if (!owner_ok) {
            log_line("WORKER", "Refusing to remove job %d directory owned by UID %lu",
                     id, (unsigned long)st.st_uid);
            return;
        }

        if (geteuid() == 0 && chmod(job_dir, 0700) < 0) {
            log_line("WORKER", "Could not make job %d directory removable: %s",
                     id, strerror(errno));
            return;
        }
        n = snprintf(checkpoint_dir, sizeof(checkpoint_dir), "%s/%s",
                     job_dir, OSN_CHECKPOINT_SUBDIR);
        if (n >= 0 && (size_t)n < sizeof(checkpoint_dir) &&
            lstat(checkpoint_dir, &st) == 0 &&
            S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode) &&
            geteuid() == 0)
            (void)chmod(checkpoint_dir, 0700);
    }

    errno = 0;
    int rc = nftw(job_dir, remove_tree_entry, 16, FTW_DEPTH | FTW_PHYS);
    if (rc != 0) {
        if (rc < 0 && errno == ENOENT)
            return;
        log_line("WORKER", "Could not clean job %d directory: %s",
                 id, (errno != 0) ? strerror(errno) : "directory traversal failed");
    } else {
        log_line("WORKER", "Cleaned up job %d directory", id);
    }
}
