#ifndef JOBSETUP_H
#define JOBSETUP_H

#include "exec.h"
#include "../common/proto.h"

#include <sys/types.h>
#include <sys/resource.h>

/* Max path length used in jobsetup. */
#define JOBSETUP_PATH_CAP 4096

/* Construct the job directory path. */
int get_job_dir(int id, char *buf, size_t cap);

/* Create the job and checkpoint directories. */
int create_job_dirs(int id);

/* Initialise the job setup system (called once at engine init). */
void jobsetup_init(void);

/* Set up child process before execvp.
   Called from the child process after fork.
   Returns 0 on success, -1 on failure.
   Sets up: job directory, privilege dropping, resource limits,
   binary copy, and output.log redirection. */
int jobsetup_child(const struct job_spec *s);

/* Clean up a finished job's directory (called from the parent). */
void jobsetup_cleanup(int id);

#endif // JOBSETUP_H