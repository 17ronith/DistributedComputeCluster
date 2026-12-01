#ifndef JOBSETUP_H
#define JOBSETUP_H

#include "exec.h"

#include <stddef.h>

/* Maximum path length used by the job setup helpers. */
#define JOBSETUP_PATH_CAP 4096

/* Build the absolute /tmp/osn_job_<id> path.  Returns -1 on invalid input. */
int get_job_dir(int id, char *buf, size_t cap);

/* Create a new, private job directory and its checkpoint subdirectory. */
int create_job_dirs(int id);

/* Initialise job setup once, from the worker's parent process. */
void jobsetup_init(void);

/*
 * Configure a forked job child before execvp().
 *
 * The function opens the optional source binary before changing directory,
 * then changes cwd and copies it into the job directory.  It chowns the job
 * tree before dropping root privileges, sets OSN_CHECKPOINT_DIR, applies
 * resource limits, and returns the path to execute in exec_path.
 *
 * exec.c redirects stdout/stderr after this function succeeds and before
 * execvp().  Setup errors are returned to exec.c through errno.  Returns 0
 * on success and -1 on failure.
 */
int jobsetup_child(const struct job_spec *s, char *exec_path, size_t exec_path_cap);

/* Remove the complete job directory after output has been drained. */
void jobsetup_cleanup(int id);

#endif /* JOBSETUP_H */
