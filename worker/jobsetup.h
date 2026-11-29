#ifndef JOBSETUP_H
#define JOBSETUP_H

#include "exec.h"
#include "../common/proto.h"
#include <sys/types.h>

#define JOBSETUP_PATH_CAP 4096

int get_job_dir(int id, char *buf, size_t cap);
int jobsetup_prepare(int id);
void jobsetup_init(void);
void jobsetup_child(const struct job_spec *s, int err_fd);
void jobsetup_cleanup(int id);

#endif /* JOBSETUP_H */
