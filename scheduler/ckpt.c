// Checkpoints and live job migration, section 14. The worker sends each new
// checkpoint a job writes; we keep the latest one per job in memory and send
// it to whichever worker runs the job next.
#include "scheduler.h"
#include "log.h"

#include <stdio.h>
#include <string.h>

// Checkpoints are meant to be a few KB. Refuse anything far bigger.
#define CKPT_MAX_BYTES (256 * 1024)

// MSG_CHECKPOINT_UP: msg_checkpoint + the bytes of checkpoint/state.
void ckpt_store(int worker_id, const char *payload, size_t len) {
    if (len < sizeof(struct msg_checkpoint)) return;
    const struct msg_checkpoint *m = (const void *)payload;
    if (len != sizeof *m + (size_t)m->size) return;

    struct job *j = job_get(m->job_id);
    // From the worker running it, or the one still stopping a preempted copy.
    if (!j || job_is_over(j) || (j->worker_id != worker_id && j->stopping_on != worker_id)) return;
    if (m->size > CKPT_MAX_BYTES) {
        log_line("SCHEDULER", "Job %d: ignoring %u-byte checkpoint from Worker %d (limit %d bytes)",
                 j->id, m->size, worker_id, CKPT_MAX_BYTES);
        return;
    }

    buf_reset(&j->ckpt);
    buf_append(&j->ckpt, payload + sizeof *m, m->size);
    j->ckpt_seq++;
    j->ckpt_ms = now_ms();
    log_line("SCHEDULER", "Job %d checkpoint #%u saved (%u bytes, from Worker %d)",
             j->id, j->ckpt_seq, m->size, worker_id);
}

// Right after a worker is chosen, before the binary. 1 = a checkpoint was sent.
int ckpt_send(const struct job *j, const struct worker *w) {
    if (!j->ckpt_seq) return 0;
    struct msg_checkpoint m = { j->id, j->ckpt_seq, (uint32_t)j->ckpt.len };
    frame_send2(&g_peers[w->peer].c, MSG_CHECKPOINT_DATA, &m, sizeof m,
                j->ckpt.data ? j->ckpt.data : "", (uint32_t)j->ckpt.len);
    log_line("SCHEDULER", "Job %d: sent checkpoint #%u (%zu bytes) -> Worker %d",
             j->id, j->ckpt_seq, j->ckpt.len, w->id);
    return 1;
}

// The "status" line: number, size and age of the latest checkpoint.
void ckpt_status(struct conn *c, const struct job *j) {
    if (j->ckpt_seq)
        line_sendf(c, "%s - Checkpoint: #%u (%zu bytes, %lds ago)", TXT_LINE,
                   j->ckpt_seq, j->ckpt.len, (now_ms() - j->ckpt_ms) / 1000);
    else if (j->state == JOB_RUNNING)
        line_sendf(c, "%s - Checkpoint: none yet", TXT_LINE);
}

// MIGRATE <job_id>: the worker sends SIGTERM (time for one last checkpoint),
// then SIGKILL 2 s later. The job stays RUNNING until the worker reports it
// stopped, so that last checkpoint has arrived before it starts elsewhere.
void job_migrate(int peer, int id) {
    struct peer *p = &g_peers[peer];
    struct job *j = job_get(id);
    if (!j) { line_sendf(&p->c, "%s No job with ID %d", TXT_ERR, id); return; }
    if (strcmp(j->user, p->user) != 0) {
        line_sendf(&p->c, "%s Job %d belongs to %s", TXT_ERR, id, j->user);
        return;
    }
    if (j->state != JOB_RUNNING) {
        line_sendf(&p->c, "%s Job %d is %s, not RUNNING, so it can't be migrated",
                   TXT_ERR, id, job_state_name(j->state));
        return;
    }
    if (j->migrating) { line_sendf(&p->c, "%s Job %d is already being migrated", TXT_ERR, id); return; }
    struct worker *w = worker_get(j->worker_id);
    if (!w || w->peer < 0) {
        line_sendf(&p->c, "%s Worker %d isn't reachable right now", TXT_ERR, j->worker_id);
        return;
    }

    struct msg_kill_job k = { j->id, KILL_MIGRATE };
    frame_send(&g_peers[w->peer].c, MSG_KILL_JOB, &k, sizeof k);
    j->migrating = 1;
    log_line("SCHEDULER", "Job %d: migrating off Worker %d (requested by %s), latest checkpoint #%u",
             j->id, w->id, p->user, j->ckpt_seq);
    if (j->ckpt_seq)
        line_sendf(&p->c, "%s Migrating Job %d off Worker %d. It will resume from checkpoint #%u.",
                   TXT_OK, j->id, w->id, j->ckpt_seq);
    else
        line_sendf(&p->c, "%s Migrating Job %d off Worker %d. It has no checkpoint yet, so it will restart from the beginning.",
                   TXT_OK, j->id, w->id);
}

// The worker reported the migrated job stopped: back to QUEUED, no attempt
// used, and the next placement avoids this worker if another qualifies.
int migrate_done(struct job *j) {
    int from = j->worker_id;
    j->migrating = 0;
    log_line("SCHEDULER", "Job %d stopped on Worker %d for migration", j->id, from);
    job_requeue(j);
    j->migrated_from = from;
    if (j->ckpt_seq)
        send_event_to_user(j->user, "Job %d stopped on Worker %d and moved back to QUEUED; it resumes from checkpoint #%u.",
                           j->id, from, j->ckpt_seq);
    else
        send_event_to_user(j->user, "Job %d stopped on Worker %d and moved back to QUEUED; it has no checkpoint, so it starts over.",
                           j->id, from);
    return 1;
}
