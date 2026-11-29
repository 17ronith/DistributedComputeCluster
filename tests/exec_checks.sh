#!/bin/sh
# exec_checks.sh: Test suite for C1-C5 worker exec engine
# Runs from project root directory or tests directory.

if [ ! -d "bin" ] && [ -d "../bin" ]; then
    cd ..
fi

PASS=0
FAIL=0
SKIP=0

check() {
    desc="$1"
    cmd="$2"
    pattern="$3"

    out=$(eval "$cmd" 2>&1)
    rc=$?

    if echo "$out" | grep -F "$pattern" >/dev/null 2>&1; then
        echo "PASS: $desc"
        PASS=$((PASS + 1))
    else
        echo "FAIL: $desc"
        echo "  Expected pattern: $pattern"
        echo "  Output was: $out"
        echo "  Exit code: $rc"
        FAIL=$((FAIL + 1))
    fi
}

check_not_running() {
    desc="$1"
    proc_name="$2"
    if pgrep -f "$proc_name" >/dev/null 2>&1; then
        echo "FAIL: $desc (process $proc_name still running)"
        pkill -9 -f "$proc_name" 2>/dev/null
        FAIL=$((FAIL + 1))
    else
        echo "PASS: $desc"
        PASS=$((PASS + 1))
    fi
}

echo "=== Running C1-C5 Exec Checks ==="

# 1. Normal command
check "echo basic execution" "./bin/exec_driver -- /bin/echo hello" "hello"

# 2. Output capture and chunking
check "chatty output capture" "./bin/exec_driver -bin bin/tests/chatty -- chatty 3" "Chatty line #3 of 3"

# 3. Exit 3
check "exit3 code diagnosis" "./bin/exec_driver -bin bin/tests/exit3 -- exit3" "Exited with code 3"

# 4. Command not found
check "exit 127 command not found" "./bin/exec_driver -- /nonexistent_cmd_xyz" "Exited with code 127 (command not found)"

# 5. SIGSEGV
check "SIGSEGV diagnosis" "./bin/exec_driver -bin bin/tests/segv -- segv" "Terminated by signal 11 (SIGSEGV - Segmentation Fault)"

# 6. SIGFPE
check "SIGFPE diagnosis" "./bin/exec_driver -bin bin/tests/fpe -- fpe" "Terminated by signal 8 (SIGFPE - Floating Point Exception)"

# 7. Wall-clock timeout on infinite_loop
check "infinite_loop wall-clock timeout" "./bin/exec_driver -bin bin/tests/infinite_loop -time 3 -- infinite_loop" "Wall-clock timeout exceeded (3s limit)"

# 8. Wall-clock timeout on sleeper
check "sleeper wall-clock timeout" "./bin/exec_driver -bin bin/tests/sleeper -time 3 -- sleeper 20" "Wall-clock timeout exceeded (3s limit)"

# 9. Cancel kill
check "cancel kill" "./bin/exec_driver -bin bin/tests/sleeper -kill CANCEL@1 -- sleeper 10" "Cancelled by user"

# 10. Migrate kill on ignore_term (grace period escalation)
check "migrate grace period escalation" "./bin/exec_driver -bin bin/tests/ignore_term -kill MIGRATE@1 -- ignore_term" "Stopped for migration"

# 11. Group kill cleans up child background processes
./bin/exec_driver -kill CANCEL@1 -- /bin/sh -c 'sleep 30 & sleep 30 & wait' >/dev/null 2>&1
check_not_running "group kill cleans background children" "sleep 30"

# 12. Telemetry
check "telemetry reporting" "./bin/exec_driver -telem -ram 2000 -time 1 -bin bin/tests/leak -- leak" "TELEM job 1:"

# 13. Memory limit (macOS RSS limit or Linux RLIMIT_AS)
if [ "$(uname -s)" = "Darwin" ]; then
    check "macOS RSS memory limit exceeded" "./bin/exec_driver -bin bin/tests/leak -ram 50 -time 10 -- leak" "Memory limit exceeded (50 MB limit)"
else
    check "Linux RLIMIT_AS leak failure" "./bin/exec_driver -bin bin/tests/leak -ram 100 -time 5 -- leak" "Malloc failed"
fi

# 14. Checkpoint counter resume test
TMP_CKPT="/tmp/osn_test_ckpt_$$"
mkdir -p "$TMP_CKPT"
OSN_CHECKPOINT_DIR="$TMP_CKPT" ./bin/tests/ckpt_counter 3 >/dev/null 2>&1
check "ckpt_counter resumes" "OSN_CHECKPOINT_DIR=$TMP_CKPT ./bin/tests/ckpt_counter 4" "Resuming from checkpoint"
rm -rf "$TMP_CKPT"

# 15. Privileged tests
if [ "$(id -u)" -eq 0 ]; then
    check "root drops privilege to nobody" "./bin/exec_driver -- /usr/bin/id" "nobody"
    check "writer_home write denied" "./bin/exec_driver -bin bin/tests/writer_home -- writer_home" "Write denied as expected"
else
    echo "SKIP: root privilege dropping (needs root)"
    echo "SKIP: writer_home (needs root)"
    SKIP=$((SKIP + 2))
fi

# 16. Verify no leftover directories
LEFT_DIRS=$(ls -d /tmp/osn_job_* 2>/dev/null | wc -l | tr -d ' ')
if [ "$LEFT_DIRS" -eq 0 ]; then
    echo "PASS: no leftover job directories"
    PASS=$((PASS + 1))
else
    echo "FAIL: leftover job directories found: $(ls -d /tmp/osn_job_* 2>/dev/null)"
    FAIL=$((FAIL + 1))
fi

echo ""
echo "=== Summary: $PASS passed, $FAIL failed, $SKIP skipped ==="
[ "$FAIL" -eq 0 ]
