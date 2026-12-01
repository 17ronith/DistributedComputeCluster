# courseproject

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

Build test programs and the standalone execution driver:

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
submit <binary> -cores N -ram MB -time S -prio P [options]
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

The client sends `MIGRATE`, `CRONS`, and `CANCEL_CRON` requests using the protocol command names. The scheduler source in this snapshot currently responds that those three operations are not supported yet; their server-side implementation is separate from the client work.

## Local execution driver

The execution driver exercises the worker engine without starting the full cluster:

```sh
./bin/exec_driver -bin bin/tests/hello -time 10 -- hello
./bin/exec_driver -telem -time 5 -- /bin/sleep 2
./bin/exec_driver -kill MIGRATE@1 -bin bin/tests/ignore_term -- ignore_term
```

Options accepted by `exec_driver` are `-bin PATH`, `-time SEC`, `-ram MB`, `-telem`, and `-kill REASON@SEC`, followed by `-- command [args...]`.

## Client mock scheduler

A lightweight mock scheduler is provided for client protocol development. It supports login, canned `nodes`/`submit`/`status`/`cancel` replies, raw `LOGDATA` streaming, follow/unfollow, and canned cron/migration replies:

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
- `mock_client_checks.py`: client protocol replies, raw log frames, live follow, asynchronous events, migration/cron command transport, and Ctrl+C unfollow handling.

Some worker checks require Linux and root privileges. Runtime tests in this snapshot were executed on Linux; macOS compilation and runtime behaviour still need to be checked on a Mac.

## Worker execution behaviour

Each job is created under `/tmp/osn_job_<job_id>/`, with a `checkpoint/` directory and `OSN_CHECKPOINT_DIR` environment variable. The child redirects stdout/stderr to `output.log`; the worker tails the file and forwards newly written bytes to the scheduler. The engine tracks telemetry, enforces configured limits, supports process-group cancellation, and cleans up the job directory after the final output and completion report.
