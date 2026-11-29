#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#ifdef __linux__
#define _GNU_SOURCE
#endif

#include "jobsetup.h"
#include "../common/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/resource.h>
#include <fcntl.h>
#include <ftw.h>
#include <pwd.h>
#include <grp.h>
#include <signal.h>

int get_job_dir(int id, char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "/tmp/osn_job_%d", id);
    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }
    return 0;
}

static int remove_cb(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf)
{
    (void)sb;
    (void)ftwbuf;
    if (typeflag == FTW_DP || typeflag == FTW_D) {
        return rmdir(fpath);
    }
    return unlink(fpath);
}

static uid_t target_uid = 0;
static gid_t target_gid = 0;

static int chown_cb(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf)
{
    (void)sb;
    (void)typeflag;
    (void)ftwbuf;
    return lchown(fpath, target_uid, target_gid);
}

static int chown_tree(const char *path, uid_t u, gid_t g)
{
    target_uid = u;
    target_gid = g;
    return nftw(path, chown_cb, 16, FTW_DEPTH | FTW_PHYS);
}

void jobsetup_init(void)
{
    if (geteuid() != 0) {
        log_line("WORKER", "WARNING: not running as root - jobs will run without privilege dropping");
    }
}

int jobsetup_prepare(int id)
{
    char job_dir[JOBSETUP_PATH_CAP];
    if (get_job_dir(id, job_dir, sizeof(job_dir)) < 0) {
        return -1;
    }

    /* Remove any existing directory cleanly without following symlinks */
    nftw(job_dir, remove_cb, 16, FTW_DEPTH | FTW_PHYS);

    if (mkdir(job_dir, 0755) < 0 && errno != EEXIST) {
        return -1;
    }

    char ckpt_dir[JOBSETUP_PATH_CAP];
    snprintf(ckpt_dir, sizeof(ckpt_dir), "%s/checkpoint", job_dir);
    if (mkdir(ckpt_dir, 0755) < 0 && errno != EEXIST) {
        return -1;
    }

    char out_path[JOBSETUP_PATH_CAP];
    snprintf(out_path, sizeof(out_path), "%s/output.log", job_dir);
    int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd < 0) {
        return -1;
    }
    close(fd);

    if (geteuid() == 0) {
        struct passwd *pw = getpwnam("nobody");
        if (pw != NULL) {
            chown_tree(job_dir, pw->pw_uid, pw->pw_gid);
        }
    }

    return 0;
}

void jobsetup_cleanup(int id)
{
    char job_dir[JOBSETUP_PATH_CAP];
    if (get_job_dir(id, job_dir, sizeof(job_dir)) < 0) {
        return;
    }
    nftw(job_dir, remove_cb, 16, FTW_DEPTH | FTW_PHYS);
}

static void child_fatal(int err_fd, const char *stage, const char *detail)
{
    if (err_fd >= 0) {
        char msg[256];
        snprintf(msg, sizeof(msg), "%s: %s", stage, detail);
        ssize_t w = write(err_fd, msg, strlen(msg));
        (void)w;
    }
    _exit(126);
}

static int apply_rlimit(int resource, rlim_t soft, rlim_t hard)
{
    struct rlimit cur;
    if (getrlimit(resource, &cur) < 0) {
        return -1;
    }
    if (geteuid() != 0) {
        if (hard > cur.rlim_max) {
            hard = cur.rlim_max;
        }
        if (soft > hard) {
            soft = hard;
        }
    }
    struct rlimit rl;
    rl.rlim_cur = soft;
    rl.rlim_max = hard;
    return setrlimit(resource, &rl);
}

void jobsetup_child(const struct job_spec *s, int err_fd)
{
    /* 1. Close fds >= 3 except err_fd, stdin <- /dev/null, reset signals */
    for (int fd = 3; fd < 256; fd++) {
        if (fd != err_fd) {
            close(fd);
        }
    }

    int null_fd = open("/dev/null", O_RDONLY);
    if (null_fd >= 0) {
        dup2(null_fd, STDIN_FILENO);
        if (null_fd > STDIN_FILENO && null_fd != err_fd) {
            close(null_fd);
        }
    }

    sigset_t set;
    sigemptyset(&set);
    sigprocmask(SIG_SETMASK, &set, NULL);

    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    signal(SIGPIPE, SIG_DFL);
    signal(SIGXCPU, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);

    /* 2. chdir into job dir, binary copy */
    char job_dir[JOBSETUP_PATH_CAP];
    if (get_job_dir(s->id, job_dir, sizeof(job_dir)) < 0) {
        child_fatal(err_fd, "job_dir", "path too long");
    }

    if (chdir(job_dir) < 0) {
        child_fatal(err_fd, "chdir", strerror(errno));
    }

    const char *run_cmd = s->argv[0];
    char copied_cmd[JOBSETUP_PATH_CAP];

    if (s->binary_path != NULL) {
        const char *base = strrchr(s->binary_path, '/');
        if (base != NULL) {
            base++;
        } else {
            base = s->binary_path;
        }

        if (base[0] == '\0' || strcmp(base, ".") == 0 || strcmp(base, "..") == 0) {
            child_fatal(err_fd, "binary_path", "invalid filename");
        }

        int src = open(s->binary_path, O_RDONLY);
        if (src < 0) {
            child_fatal(err_fd, "open_binary", strerror(errno));
        }

        int dst = open(base, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0755);
        if (dst < 0) {
            close(src);
            child_fatal(err_fd, "create_binary", strerror(errno));
        }

        char copy_buf[16384];
        ssize_t n;
        while ((n = read(src, copy_buf, sizeof(copy_buf))) > 0) {
            ssize_t w = write(dst, copy_buf, (size_t)n);
            if (w != n) {
                close(src);
                close(dst);
                child_fatal(err_fd, "write_binary", strerror(errno));
            }
        }
        close(src);
        close(dst);

        snprintf(copied_cmd, sizeof(copied_cmd), "./%s", base);
        run_cmd = copied_cmd;
    }

    /* 3 & 4. Root only: chown tree to nobody, drop privileges */
    if (geteuid() == 0) {
        struct passwd *pw = getpwnam("nobody");
        if (pw == NULL) {
            child_fatal(err_fd, "getpwnam", "nobody user not found");
        }

        if (chown_tree(".", pw->pw_uid, pw->pw_gid) < 0) {
            child_fatal(err_fd, "chown_tree", strerror(errno));
        }

        if (setgroups(0, NULL) < 0) {
            child_fatal(err_fd, "setgroups", strerror(errno));
        }

        if (setgid(pw->pw_gid) < 0) {
            child_fatal(err_fd, "setgid", strerror(errno));
        }

        if (setuid(pw->pw_uid) < 0) {
            child_fatal(err_fd, "setuid", strerror(errno));
        }

        if (getuid() == 0 || geteuid() == 0) {
            child_fatal(err_fd, "privilege_drop", "still running as root");
        }
    }

    /* 5. Resource limits */
    if (s->time_s > 0) {
        apply_rlimit(RLIMIT_CPU, (rlim_t)s->time_s, (rlim_t)(s->time_s + 1));
    }

    if (s->ram_mb > 0) {
        rlim_t ram_bytes = (rlim_t)s->ram_mb * 1024ULL * 1024ULL;
#ifdef __linux__
        if (apply_rlimit(RLIMIT_AS, ram_bytes, ram_bytes) < 0) {
            child_fatal(err_fd, "setrlimit_as", strerror(errno));
        }
#else
        (void)apply_rlimit(RLIMIT_AS, ram_bytes, ram_bytes);
#endif
    }

    apply_rlimit(RLIMIT_NPROC, OSN_NPROC_LIMIT, OSN_NPROC_LIMIT);
    apply_rlimit(RLIMIT_CORE, 0, 0);

    /* 6. Environment */
    char ckpt_path[JOBSETUP_PATH_CAP];
    snprintf(ckpt_path, sizeof(ckpt_path), "%s/checkpoint", job_dir);
    setenv("OSN_CHECKPOINT_DIR", ckpt_path, 1);

    char id_str[32];
    snprintf(id_str, sizeof(id_str), "%d", s->id);
    setenv("OSN_JOB_ID", id_str, 1);

    /* 7. Output redirection to output.log */
    int out_fd = open("output.log", O_WRONLY | O_APPEND | O_NOFOLLOW);
    if (out_fd < 0) {
        child_fatal(err_fd, "open_output_log", strerror(errno));
    }

    if (dup2(out_fd, STDOUT_FILENO) < 0 || dup2(out_fd, STDERR_FILENO) < 0) {
        close(out_fd);
        child_fatal(err_fd, "dup2_output", strerror(errno));
    }
    close(out_fd);
    close(err_fd);

    /* 8. Exec */
    if (s->binary_path != NULL) {
        char *child_argv[EXEC_MAX_ARGS + 1];
        child_argv[0] = (char *)run_cmd;
        int k = 1;
        while (s->argv[k] != NULL && k < EXEC_MAX_ARGS) {
            child_argv[k] = s->argv[k];
            k++;
        }
        child_argv[k] = NULL;
        execv(run_cmd, child_argv);
    } else {
        execvp(s->argv[0], s->argv);
    }

    _exit(127);
}
