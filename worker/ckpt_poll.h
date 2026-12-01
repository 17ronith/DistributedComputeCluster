#ifndef CKPT_POLL_H
#define CKPT_POLL_H

#include <stddef.h>

// Checkpoints, worker side (section 14).

// send(id, data, len) gets every new checkpoint a job writes.
void ckpt_init(void (*send)(int id, const char *data, size_t len));

void ckpt_poll_all(void);        // every 500 ms: check every running job
void ckpt_poll(int id);          // check one job now (its final checkpoint, before JOB_DONE)
void ckpt_baseline(int id);      // remember the current file without sending it
void ckpt_forget(int id);        // the job is gone

// A checkpoint from the scheduler, kept until the job's ASSIGN_JOB arrives.
void ckpt_restore_save(int id, const char *data, size_t len);
const char *ckpt_restore_get(int id, size_t *len);   // NULL if none
void ckpt_restore_drop(int id);

#endif
