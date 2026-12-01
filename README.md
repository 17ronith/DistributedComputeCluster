# OSN Distributed Compute Cluster

This repository contains the scheduler, worker, command-line client, shared networking/protocol code, and local test programs for the OSN course project.

## Build

From the repository root:

```sh
make clean
make -j4
```

The default worker build uses `worker/exec.c`. To build the worker with the stub engine instead:

```sh
make clean
make EXEC=stub
```

`make` also builds `bin/mock_sched` (from `tools/`). Build the test programs and the standalone execution driver with:

```sh
make -C tests
```

## Run the cluster

Start a scheduler (the scheduler command line expects a TCP port and scheduling policy):

```sh
./bin/scheduler 9000 FIFO
```

Start a worker in another terminal:

```sh
./bin/worker 127.0.0.1 9000 -cores 4 -ram 4096
```

Start the client in another terminal:

```sh
./bin/client 127.0.0.1 9000 -user your_username
```

The client also supports discovery. Use the same discovery UDP port for the scheduler and client when overriding the default.

## Client commands

```text
nodes
submit <binary> -cores N -ram MB -time S -prio P [-gpu N] [-group G]
       [-depends-on 1,2,g3] [-preemptible] [-every S]
status <job_id>
cancel <job_id>
logs <job_id>
logs <job_id> -f
migrate <job_id>
crons
cancel-cron <cron_id>
help
exit
```

The client resolves a program path to an absolute path before sending it, so the scheduler can read it from any directory. Paths may contain spaces.

### Preemption (section 10)

`-preemptible` marks a job that may be killed to make room. When a priority 1 job fits on no worker, the scheduler kills just enough preemptible jobs on one worker (lowest priority first, then newest) and starts it there. Killed jobs go back to `QUEUED` without using an attempt, wait until the priority 1 job has started, and resume from their last checkpoint.

### Recurring jobs (section 12)

`-every S` registers a template instead of a job:

```text
client> submit ./healthcheck.sh -cores 1 -ram 50 -time 10 -prio 2 -every 30
[Client] Recurring job registered. Cron ID assigned: 1 (every 30 s)
[Event] Cron 1 injected Job 7 (run #1).
```

The first copy is queued immediately, then one every `S` seconds. `crons` lists the templates (id, interval, runs, status, user, command) and `cancel-cron <id>` stops future copies only. `-every` can't be combined with `-depends-on`.

### Checkpoints and migration (section 14)

Every job gets `OSN_CHECKPOINT_DIR`. A job that writes `$OSN_CHECKPOINT_DIR/state` (write a temp file, then `rename()` it) resumes from it after a migration, a preemption or a worker death. `tests/ckpt_counter` is an example. The worker checks the file every 500 ms and the scheduler keeps the latest copy, which `status` shows:

```text
client> migrate 6
[Client] Migrating Job 6 off Worker 1001. It will resume from checkpoint #4.
[Event] Job 6 stopped on Worker 1001 and moved back to QUEUED; it resumes from checkpoint #5.
[Event] Job 6 RUNNING on Worker 1002.
```

`migrate` sends `SIGTERM`, so the job can write one last checkpoint, then `SIGKILL` 2 s later. The job does not lose an attempt and avoids the worker it left if another one qualifies.

## Local execution driver

The execution driver exercises the worker engine without starting the full cluster:

```sh
./bin/exec_driver -bin bin/tests/hello -time 10 -- hello
./bin/exec_driver -telem -time 5 -- /bin/sleep 2
./bin/exec_driver -kill MIGRATE@1 -bin bin/tests/ignore_term -- ignore_term
```

Options accepted by `exec_driver` are `-bin PATH`, `-time SEC`, `-ram MB`, `-telem`, and `-kill REASON@SEC`, followed by `-- command [args...]`.

## Client mock scheduler

A lightweight mock scheduler is provided for client protocol development. It supports login, canned `nodes`/`submit`/`status`/`cancel` replies, raw `LOGDATA` streaming, follow/unfollow, and cron/migration replies in the real scheduler's format:

```sh
./bin/mock_sched 9100
./bin/client 127.0.0.1 9100 -user test_user
```

It is only a client-development fixture; it does not run real jobs or replace the full scheduler.

## Tests

Build the test binaries with `make -C tests`. Run the supplied runtime checks with:

```sh
make -C tests test
```

The test target runs three suites:

- `exec_checks.sh`: worker execution, resource limits, output capture, termination, process-group cleanup, diagnosis, telemetry, checkpoint-path handling, and root privilege dropping.
- `client_checks.sh`: discovery, login, command validation, submission, status, cancellation, and queue-capacity handling.
- `mock_client_checks.py`: client protocol replies, raw log frames, live follow, asynchronous events, migrate and cron replies, and Ctrl+C unfollow handling.

The milestone checks run the real scheduler and workers end to end:

```sh
python3 tests/check.py m1        # also m2, m3, m4
sudo python3 tests/check.py m1   # as root, so the isolation checks run too
```

`m3` covers caching and the LRU limit, quotas, preemption and cron. `m4` covers checkpoint resume after `migrate` and after a worker dies. Some worker checks require Linux and root privileges. The milestone checks also pass on macOS without root, with the isolation checks skipped.

The LRU programs `tests/lru_a`, `lru_b` and `lru_c` are about 0.7 MB on disk each, so `OSN_CACHE_SIZE_MB=2` evicts one of them when a third arrives.

If an earlier run as root left `/tmp/osn_job_<id>` folders owned by `nobody`, a non-root worker cannot reuse those job IDs. Remove them with `sudo rm -rf /tmp/osn_job_*`.

## Worker execution behaviour

Each job is created under `/tmp/osn_job_<job_id>/`, with a `checkpoint/` directory and `OSN_CHECKPOINT_DIR` environment variable. The child redirects stdout/stderr to `output.log`; the worker tails the file and forwards newly written bytes to the scheduler. The engine tracks telemetry, enforces configured limits, supports process-group cancellation, and cleans up the job directory after the final output and completion report.
