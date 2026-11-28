#include "jobsetup.h"
#include "../common/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <fcntl.h>
#include <ftw.h>


/* Max path length used in jobsetup. */
#define JOBSETUP_PATH_CAP 4096


/* Construct the job directory path. */
int get_job_dir(int id, char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "/tmp/osn_job_%d", id);

    if (n < 0 || (size_t)n >= cap) {
        return -1;
    }

    return 0;
}


/* Create the job and checkpoint directories. */
int create_job_dirs(int id)
{
    char job_dir[JOBSETUP_PATH_CAP];
    char checkpoint_dir[JOBSETUP_PATH_CAP];

    if (get_job_dir(id, job_dir, sizeof(job_dir)) < 0) {
        return -1;
    }

    int n = snprintf(checkpoint_dir, sizeof(checkpoint_dir),
                     "%s/checkpoint", job_dir);

    if (n < 0 || (size_t)n >= sizeof(checkpoint_dir)) {
        return -1;
    }

    if (mkdir(job_dir, 0700) < 0) {
        if (errno != EEXIST) {
            log_line("EXEC", "mkdir job directory failed for job %d: %s",
                     id, strerror(errno));
            return -1;
        }

        struct stat st;

        if (stat(job_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
            log_line("EXEC", "Invalid job directory for job %d: %s", id, job_dir);
            return -1;
        }
    }

    if (chmod(job_dir, 0700) < 0) {
        log_line("EXEC", "chmod job directory failed for job %d: %s",
                 id, strerror(errno));
        return -1;
    }

    if (mkdir(checkpoint_dir, 0700) < 0 && errno != EEXIST) {
        log_line("EXEC", "mkdir checkpoint directory failed for job %d: %s",
                 id, strerror(errno));
        return -1;
    }

    struct stat st;

    if (stat(checkpoint_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
        log_line("EXEC", "Invalid checkpoint directory for job %d", id);
        return -1;
    }

    if (chmod(checkpoint_dir, 0700) < 0) {
        log_line("EXEC", "chmod checkpoint directory failed for job %d: %s",
                 id, strerror(errno));
        return -1;
    }

    log_line("EXEC", "Created job directory: %s", job_dir);

    return 0;
}


/* Executed in the child process after fork.
   Sets up the job: chdir, binary copy, privilege dropping,
   resource limits, and output.log redirection.
   Returns 0 on success, -1 on failure. */
int jobsetup_child(const struct job_spec *s)
{
    char job_dir[JOBSETUP_PATH_CAP];

    /* Get job directory path. */
    get_job_dir(s->id, job_dir, sizeof(job_dir));

    /* Change working directory to the job directory. */
    if (chdir(job_dir) < 0) {
        log_line("EXEC", "Could not chdir to job directory for job %d", s->id);
        return -1;
    }

    /* Copy binary if binary_path is specified. */
    if (s->binary_path != NULL) {
        char dest_path[JOBSETUP_PATH_CAP];
        snprintf(dest_path, sizeof(dest_path), "%s/%s", job_dir, s->binary_path);

        /* Remove existing file first. */
        unlink(dest_path);

        /* Copy the binary into the job directory. */
        int src_fd = open(s->binary_path, O_RDONLY);
        if (src_fd < 0) {
            log_line("EXEC", "Could not open binary for job %d: %s",
                     s->id, strerror(errno));
            return -1;
        }

        int dst_fd = open(dest_path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
        if (dst_fd < 0) {
            log_line("EXEC", "Could not open dest binary for job %d: %s",
                     s->id, strerror(errno));
            close(src_fd);
            return -1;
        }

        char buf[4096];
        ssize_t n;
        while ((n = read(src_fd, buf, sizeof(buf))) > 0) {
            if (write(dst_fd, buf, n) != n) {
                log_line("EXEC", "Could not write binary for job %d: %s",
                         s->id, strerror(errno));
                close(src_fd);
                close(dst_fd);
                return -1;
            }
        }
        close(src_fd);
        close(dst_fd);
    }

    /* Drop privileges if running as root. */
#ifdef __APPLE__
    if (geteuid() == 0) {
        /* Setgid to nobody first, then setuid to nobody. */
        setgid((gid_t)-2);  // nobody primary group
        setuid((uid_t)-2);  // nobody user
    } else {
        log_line("EXEC", "Warning: jobs will run without privilege dropping");
    }
#elif defined(__linux__)
    if (geteuid() == 0) {
        /* Setgid to nogroup (gid_t -2), then setuid to nobody (uid_t -2). */
        setgid((gid_t)-2);
        setuid((uid_t)-2);
    } else {
        log_line("EXEC", "Warning: jobs will run without privilege dropping");
    }
#endif

    /* Apply resource limits. */
    if (s->ram_mb > 0) {
#ifdef __APPLE__
        /* On macOS, RLIMIT_AS is ignored; we'll watch RSS later. */
        log_line("EXEC", "Warning: RLIMIT_AS not enforced on macOS; RSS watch later");
#else
        rlim_t memory_limit = (rlim_t)s->ram_mb * 1024 * 1024;
        struct rlimit rl;
        rl.rlim_cur = memory_limit;
        rl.rlim_max = memory_limit;
        if (setrlimit(RLIMIT_AS, &rl) < 0) {
            log_line("EXEC", "Could not set RLIMIT_AS for job %d: %s",
                     s->id, strerror(errno));
        }
#endif
    }

    /* Apply CPU limit (RLIMIT_CPU = time in seconds). */
    if (s->time_s > 0) {
        struct rlimit rl;
        rl.rlim_cur = (rlim_t)s->time_s;
        rl.rlim_max = (rlim_t)s->time_s;
        if (setrlimit(RLIMIT_CPU, &rl) < 0) {
            log_line("EXEC", "Could not set RLIMIT_CPU for job %d: %s",
                     s->id, strerror(errno));
        }
    }

    /* Apply NPROC limit. */
    {
        struct rlimit rl;
        rl.rlim_cur = OSN_NPROC_LIMIT;  /* 64 from proto.h */
        rl.rlim_max = OSN_NPROC_LIMIT;
        if (setrlimit(RLIMIT_NPROC, &rl) < 0) {
            log_line("EXEC", "Could not set RLIMIT_NPROC for job %d: %s",
                     s->id, strerror(errno));
        }
    }

    /* Apply core dump limit. */
    {
        struct rlimit rl;
        rl.rlim_cur = 0;
        rl.rlim_max = 0;
        if (setrlimit(RLIMIT_CORE, &rl) < 0) {
            log_line("EXEC", "Could not set RLIMIT_CORE for job %d: %s",
                     s->id, strerror(errno));
        }
    }

    /* Open output.log O_WRONLY|O_APPEND|O_NOFOLLOW. */
    char output_path[JOBSETUP_PATH_CAP];
    if (get_job_dir(s->id, output_path, sizeof(output_path)) < 0) {
        return -1;
    }
    strcat(output_path, "/output.log");

    int output_fd = open(output_path,
                         O_WRONLY | O_APPEND | O_NOFOLLOW,
                         0600);
    if (output_fd < 0) {
        /* Try creating it if it doesn't exist. */
        output_fd = open(output_path,
                         O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (output_fd < 0) {
            log_line("EXEC", "Could not open output.log for job %d: %s",
                     s->id, strerror(errno));
            return -1;
        }
    }

    /* Redirect stdout and stderr to output.log. */
    if (dup2(output_fd, STDOUT_FILENO) < 0) {
        log_line("EXEC", "dup2 stdout failed for job %d: %s",
                 s->id, strerror(errno));
        close(output_fd);
        return -1;
    }

    if (dup2(output_fd, STDERR_FILENO) < 0) {
        log_line("EXEC", "dup2 stderr failed for job %d: %s",
                 s->id, strerror(errno));
        close(output_fd);
        return -1;
    }

    /* Close the original fd since dup2 took over. */
    close(output_fd);

    return 0;
}


/* Initialise the job setup system (called once at engine init). */
void jobsetup_init(void)
{
    log_line("EXEC", "Job setup system initialized");
}


/* Clean up a finished job's directory (called from the parent). */
void jobsetup_cleanup(int id)
{
    char job_dir[JOBSETUP_PATH_CAP];

    if (get_job_dir(id, job_dir, sizeof(job_dir)) < 0) {
        return;
    }

    /* Remove the entire job directory tree. */
    /* Use nftw to remove with FTW_DEPTH | FTW_PHYS to avoid following symlinks. */
    int removed = nftw(job_dir, NULL, 16, FTW_DEPTH | FTW_PHYS);
    if (removed != 0) {
        log_line("EXEC", "Could not clean up job %d directory: nftw returned %d",
                 id, removed);
    } else {
        log_line("EXEC", "Cleaned up job %d directory", id);
    }
}