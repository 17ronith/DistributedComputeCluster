#!/bin/sh
# client_checks.sh: Test suite for C6 client core
# Runs from project root directory or tests directory.

if [ ! -d "bin" ] && [ -d "../bin" ]; then
    cd ..
fi

PASS=0
FAIL=0

cleanup() {
    if [ -n "$SCHED_PID" ]; then
        kill -9 "$SCHED_PID" 2>/dev/null || true
    fi
    if [ -n "$WORKER_PID" ]; then
        kill -9 "$WORKER_PID" 2>/dev/null || true
    fi
}
trap cleanup EXIT INT TERM

# Pick random high ports
SCHED_PORT=$(( 20000 + ( $$ % 10000 ) ))
DISC_PORT=$(( SCHED_PORT + 1000 ))

echo "=== Starting Scheduler on port $SCHED_PORT (discovery $DISC_PORT) ==="
./bin/scheduler "$SCHED_PORT" FIFO -discovery-port "$DISC_PORT" >/dev/null 2>&1 &
SCHED_PID=$!
sleep 0.5

if ! kill -0 "$SCHED_PID" 2>/dev/null; then
    echo "FAIL: Scheduler failed to start"
    exit 1
fi

check_output() {
    desc="$1"
    cmd="$2"
    pattern="$3"

    out=$(eval "$cmd" 2>&1)
    if echo "$out" | grep -F "$pattern" >/dev/null 2>&1; then
        echo "PASS: $desc"
        PASS=$((PASS + 1))
    else
        echo "FAIL: $desc"
        echo "  Expected pattern: $pattern"
        echo "  Output was: $out"
        FAIL=$((FAIL + 1))
    fi
}

echo "=== Running C6 Client Checks ==="

# 1. Discovery on loopback
check_output "discovery on loopback" \
    "printf 'exit\n' | ./bin/client -discovery-port $DISC_PORT -user disc_user" \
    "Logged in as disc_user."

# 2. -user flag skips username prompt
check_output "-user skips prompt" \
    "printf 'exit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "Logged in as lordz."

# 3. Interactive login prompts for username and rejects invalid username
check_output "login prompt re-asks on invalid username" \
    "printf 'invalid user!\nvalid_user\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -discovery-port $DISC_PORT" \
    "Logged in as valid_user."

# 4. Local validation: missing flags
check_output "submit missing required flags" \
    "printf 'submit ls -cores 1\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: Missing required flags"

# 5. Local validation: invalid priority
check_output "submit invalid priority (4)" \
    "printf 'submit ls -cores 1 -ram 64 -time 5 -prio 4\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: -prio must be 1, 2, or 3"

# 6. Local validation: non-numeric cores
check_output "submit non-numeric cores" \
    "printf 'submit ls -cores abc -ram 64 -time 5 -prio 1\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: -cores requires a positive integer"

# 7. Local validation: duplicate flag
check_output "submit duplicate flag" \
    "printf 'submit ls -cores 1 -cores 2 -ram 64 -time 5 -prio 1\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: Duplicate flag -cores"

# 8. Local validation: -every with -depends-on
check_output "submit -every with -depends-on" \
    "printf 'submit ls -cores 1 -ram 64 -time 5 -prio 1 -depends-on 1 -every 10\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: -every cannot be used with -depends-on"

# 9. Local validation: invalid cancel id
check_output "cancel invalid id" \
    "printf 'cancel abc\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: Invalid job ID"

# 10. Local validation: invalid status id
check_output "status invalid id" \
    "printf 'status 0\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: Invalid job ID"

# 10a. Local validation: malformed logs ID
check_output "logs invalid id" \
    "printf 'logs abc\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: Invalid job ID"

# 10b. Local validation: invalid migrate ID
check_output "migrate invalid id" \
    "printf 'migrate 0\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: Invalid job ID"

# 10c. Local validation: invalid cron ID
check_output "cancel-cron invalid id" \
    "printf 'cancel-cron 0\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: Invalid cron ID"

# 10d. Local validation: empty dependency item
check_output "submit malformed dependency list" \
    "printf 'submit ls -cores 1 -ram 64 -time 5 -prio 1 -depends-on 1,,2\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Error: -depends-on requires a comma-separated list"

# 11. Nodes table display
check_output "nodes command" \
    "printf 'nodes\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "Cluster Status"

# 12. Submit job (path without slash)
check_output "submit path command" \
    "printf 'submit ls -cores 1 -ram 64 -time 5 -prio 1\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "Job ID assigned: 1"

# 13. Status of submitted job
check_output "status command" \
    "printf 'status 1\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "Job 1 [QUEUED]"

# 14. Cancel job and async event
check_output "cancel command and event" \
    "printf 'cancel 1\nexit\n' | ./bin/client 127.0.0.1 $SCHED_PORT -user lordz -discovery-port $DISC_PORT" \
    "[Client] Job 1 cancelled"

# 15. Queue full test (fill queue with 1024 jobs, 1025th returns queue full)
echo "Testing queue capacity (submitting 1025 jobs)..."
python3 -c "
import subprocess
cmds = []
for i in range(1025):
    cmds.append('submit ls -cores 999 -ram 64 -time 5 -prio 1')
cmds.append('exit')
input_data = '\n'.join(cmds) + '\n'

p = subprocess.Popen(['./bin/client', '127.0.0.1', '$SCHED_PORT', '-user', 'filler', '-discovery-port', '$DISC_PORT'],
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
stdout, _ = p.communicate(input=input_data, timeout=15)
if 'The job queue is full. Try again later.' in stdout:
    print('QUEUE_FULL_OK')
else:
    print('QUEUE_FULL_FAILED')
" > /tmp/queue_full_res.txt

if grep -q "QUEUE_FULL_OK" /tmp/queue_full_res.txt; then
    echo "PASS: queue full error on 1025th job"
    PASS=$((PASS + 1))
else
    echo "FAIL: queue full error on 1025th job"
    FAIL=$((FAIL + 1))
fi
rm -f /tmp/queue_full_res.txt

echo ""
echo "=== Summary: $PASS passed, $FAIL failed ==="
[ "$FAIL" -eq 0 ]
