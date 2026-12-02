#!/usr/bin/env python3
# tests/check.py
# Runs the Milestone 1 or Milestone 2 checks against the real scheduler and
# worker in bin/, and prints PASS / FAIL / SKIP for each one. Owner: Ronith.
#
#   python3 tests/check.py m1         (or m2, m3, m4)
#   sudo python3 tests/check.py m1    run as root so the isolation checks run too
#
# It talks to the scheduler over the text protocol directly instead of using
# the client, so a failure here points at the scheduler, worker or job runner.
# It builds its own small test programs, so it knows exactly what each does.

import os, re, shutil, signal, socket, subprocess, sys, tempfile, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BIN = os.path.join(ROOT, "bin")
WORK = tempfile.mkdtemp(prefix="osn_check_")
os.chmod(WORK, 0o755)   # the job's user (nobody) must be able to read the programs
IS_ROOT = hasattr(os, "geteuid") and os.geteuid() == 0
results = []
procs = []

# ===================================================================
# Test programs
# ===================================================================

PROGRAMS = {
    "t_hello": 'int main(void){ printf("OSN_MARKER_HELLO\\n"); return 0; }',
    "t_sleep": 'int main(void){ sleep(60); return 0; }',
    "t_exit3": 'int main(void){ return 3; }',
    "t_segv": 'int main(void){ volatile int *p = 0; *p = 1; return 0; }',
    # raise() instead of dividing by zero: Apple's M-series chips don't trap on 1/0.
    "t_fpe": 'int main(void){ raise(SIGFPE); return 0; }',
    "t_chatty": 'int main(void){ for (int i = 1; i <= 6; i++) { printf("tick %d\\n", i); fflush(stdout); usleep(500000); } return 0; }',
    # Grows by 5 MB every 0.3 s, touching the memory so it really counts.
    "t_leak": 'int main(void){ for (int i = 0; i < 25; i++) { char *p = malloc(5 << 20); if (!p) return 4; memset(p, 1, 5 << 20); usleep(300000); } return 0; }',
    # 300 MB at once: must fail under a 64 MB limit.
    "t_bigmem": 'int main(void){ char *p = malloc(300u << 20); if (!p) return 4; memset(p, 1, 300u << 20); sleep(3); return 0; }',
    # Exit 0 = the write was refused (good), exit 3 = it worked (isolation broken).
    # Counts to 16, one step every 0.4 s, checkpointing each step via tmp + rename (14).
    # Says where it started, so a test can tell a resume from a restart.
    "t_ckpt": r'''
static volatile sig_atomic_t stop;
static void on_term(int s) { (void)s; stop = 1; }
static void save(const char *dir, int n) {
    char tmp[512], dst[512];
    snprintf(tmp, sizeof tmp, "%s/state.tmp", dir);
    snprintf(dst, sizeof dst, "%s/state", dir);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%d\n", n);
    fclose(f);
    rename(tmp, dst);
}
int main(void) {
    signal(SIGTERM, on_term);
    const char *dir = getenv("OSN_CHECKPOINT_DIR");
    int n = 0;
    char path[512];
    snprintf(path, sizeof path, "%s/state", dir ? dir : ".");
    FILE *f = dir ? fopen(path, "r") : NULL;
    if (f) { if (fscanf(f, "%d", &n) != 1) n = 0; fclose(f); }
    printf("started at step %d\n", n); fflush(stdout);
    while (n < 16) {
        if (stop) { if (dir) save(dir, n); printf("SIGTERM at step %d\n", n); fflush(stdout); return 1; }
        usleep(400000);
        n++;
        if (dir) save(dir, n);
        printf("step %d\n", n); fflush(stdout);
    }
    return 0;
}''',
    "t_write_etc": 'int main(void){ FILE *f = fopen("/etc/osn_isolation_test", "w"); if (f) { fclose(f); unlink("/etc/osn_isolation_test"); return 3; } return 0; }',
}
HEADERS = "#include <stdio.h>\n#include <stdlib.h>\n#include <string.h>\n#include <signal.h>\n#include <unistd.h>\n"

def build_programs():
    for name, body in PROGRAMS.items():
        src = os.path.join(WORK, name + ".c")
        with open(src, "w") as f:
            f.write(HEADERS + body + "\n")
        subprocess.run(["cc", "-O0", "-o", os.path.join(WORK, name), src], check=True)

def prog(name, copy_as=None):
    # A fresh copy under another name, so "is it still running?" checks are exact.
    path = os.path.join(WORK, name)
    if copy_as:
        dst = os.path.join(WORK, copy_as)
        shutil.copy(path, dst)
        path = dst
    return path

# ===================================================================
# Running the cluster
# ===================================================================

_port = [20000 + (os.getpid() % 2000) * 10]

def next_port():
    _port[0] += 1
    return _port[0]

class Proc:
    def __init__(self, args, name, stdin=subprocess.DEVNULL, env=None):
        self.log = os.path.join(WORK, name + ".log")
        self.p = subprocess.Popen(args, stdin=stdin, stdout=open(self.log, "w"), stderr=subprocess.STDOUT,
                                  env=env)
        procs.append(self)

    def text(self):
        with open(self.log, errors="replace") as f:
            return f.read()

    def wait_log(self, pattern, timeout=10):
        end = time.time() + timeout
        while time.time() < end:
            m = re.search(pattern, self.text())
            if m:
                return m
            time.sleep(0.1)
        return None

    def alive(self):
        return self.p.poll() is None

    def kill(self, sig=signal.SIGKILL):
        if self.alive():
            self.p.send_signal(sig)

def stale_job_ids():
    # /tmp/osn_job_<id> folders left behind by a run as another user (e.g. an
    # earlier sudo run) can't be removed, so jobs with those IDs would fail to
    # start. Returns the highest such ID, so the cluster can step past them.
    if IS_ROOT:
        return 0
    top = 0
    for name in os.listdir("/tmp"):
        m = re.match(r"osn_job_(\d+)$", name)
        if m and os.stat(os.path.join("/tmp", name)).st_uid != os.getuid():
            top = max(top, int(m.group(1)))
    return top

class Cluster:
    def __init__(self, algo="FIFO"):
        self.port, self.dport = next_port(), next_port()
        self.sched = Proc([os.path.join(BIN, "scheduler"), str(self.port), algo,
                           "-discovery-port", str(self.dport)], "sched_%d" % self.port)
        self.sched.wait_log(r"Listening for incoming connections", 5)
        self.workers = []
        burn = stale_job_ids()
        if burn:
            # No workers yet, so these just sit QUEUED and get cancelled.
            c = Client(self.port, "setup")
            for _ in range(burn):
                r = c.cmd("SUBMIT ls -cores 1 -ram 1 -time 1 -prio 3") or ""
                if r.startswith("OK SUBMITTED"):
                    c.cmd("CANCEL " + r.split()[2])
            c.s.close()

    def worker(self, cores=1, ram=1000, extra=(), stdin=subprocess.DEVNULL, wait=True,
               cache_dir=None, cache_mb=None):
        n = len(self.workers) + 1
        # Every worker gets its own cache folder (spec 13), never the repo's cache/.
        env = dict(os.environ)
        env["OSN_CACHE_DIR"] = cache_dir or os.path.join(WORK, "cache_%d_%d" % (self.port, n))
        if cache_mb is not None:
            env["OSN_CACHE_SIZE_MB"] = str(cache_mb)
        w = Proc([os.path.join(BIN, "worker")] + list(extra) +
                 ["-cores", str(cores), "-ram", str(ram), "-discovery-port", str(self.dport)],
                 "worker_%d_%d" % (self.port, n), stdin=stdin, env=env)
        w.cache_dir = env["OSN_CACHE_DIR"]
        w.id = None
        if wait:
            m = w.wait_log(r"Registered successfully\. ID: (\d+)", 10)
            w.id = int(m.group(1)) if m else None
        self.workers.append(w)
        return w

    def worker_by_id(self, wid):
        for w in self.workers:
            if w.id is None:
                m = re.search(r"Registered successfully\. ID: (\d+)", w.text())
                w.id = int(m.group(1)) if m else None
            if w.id == wid:
                return w
        return None

    def stop(self):
        for w in self.workers:
            w.kill()
        self.sched.kill()

class Client:
    # Speaks the text protocol from proto.h, including LOGDATA's raw bytes.
    def __init__(self, port, user):
        self.s = socket.create_connection(("127.0.0.1", port))
        self.s.settimeout(0.05)
        self.buf = b""
        self.lines = []   # (time, text); output arrives as "DATA <id> <text>"
        self.send("USER " + user)
        self.wait(r"^WELCOME", 3)

    def send(self, line):
        self.s.sendall((line + "\n").encode())

    def pump(self, secs):
        end = time.time() + secs
        while True:
            try:
                d = self.s.recv(65536)
                if d:
                    self.buf += d
            except socket.timeout:
                pass
            except OSError:
                return
            self._parse()
            if time.time() >= end:
                return

    def _parse(self):
        while b"\n" in self.buf:
            line, rest = self.buf.split(b"\n", 1)
            text = line.decode(errors="replace")
            m = re.match(r"^LOGDATA (\d+) (\d+)$", text)
            if m:
                n = int(m.group(2))
                if len(rest) < n:
                    return   # wait for the rest of the raw bytes
                data, rest = rest[:n], rest[n:]
                text = "DATA %s %s" % (m.group(1), data.decode(errors="replace"))
            self.buf = rest
            self.lines.append((time.time(), text))

    def wait(self, pattern, timeout=5, start=0):
        # First line matching pattern at index >= start, or None.
        end = time.time() + timeout
        while True:
            for k in range(start, len(self.lines)):
                if re.search(pattern, self.lines[k][1]):
                    return self.lines[k][1]
            if time.time() >= end:
                return None
            self.pump(0.1)

    def cmd(self, line, timeout=3):
        # Sends a command and returns its reply: one OK/ERR line, or a LINE...END block.
        start = len(self.lines)
        self.send(line)
        end = time.time() + timeout
        while time.time() < end:
            self.pump(0.05)
            block = []
            for _, t in self.lines[start:]:
                if t.startswith(("OK ", "ERR ")) and not block:
                    return t
                if t.startswith("LINE "):
                    block.append(t[5:])
                elif t == "END":
                    return "\n".join(block)
        return None

    def mark(self):
        return len(self.lines)

def check(name, ok, detail=""):
    tag = "PASS" if ok else "FAIL"
    results.append((tag, name))
    print("  [%s] %s%s" % (tag, name, ("  (" + detail + ")") if detail and not ok else ""))

def skip(name, why):
    results.append(("SKIP", name))
    print("  [SKIP] %s  (%s)" % (name, why))

F = "-cores 1 -ram 100 -time 20 -prio 2"

# ===================================================================
# Milestone 1
# ===================================================================

def m1():
    print("\n== 2A-C: startup, discovery, registration")
    c = Cluster("FIFO")
    s = c.sched.text()
    check("2A scheduler startup logs", all(x in s for x in [
        "Started on port %d. Algorithm: FIFO" % c.port,
        "Discovery responder listening on UDP port %d." % c.dport,
        "Listening for incoming connections..."]))
    w = c.worker()
    check("2B/2C worker finds scheduler by discovery and registers",
          w.id is not None and "Scheduler found at" in w.text(), w.text()[-300:])

    big = c.worker(cores=9999, ram=99999999)
    m = re.search(r"Worker %s connected\. Cores: (\d+), RAM: (\d+)MB" % big.id, c.sched.text())
    check("2B cores/RAM capped at what the machine has, with a warning",
          m and int(m.group(1)) <= (os.cpu_count() or 1) and "WARNING" in big.text())

    fb = Proc([os.path.join(BIN, "worker"), "127.0.0.1", str(c.port), "-cores", "1", "-ram", "100",
               "-discovery-port", str(next_port())], "worker_fallback")
    check("2C no discovery reply -> uses the fallback address",
          fb.wait_log(r"Registered successfully", 12) is not None and "using fallback" in fb.text())
    fb.kill()

    lone = Proc([os.path.join(BIN, "worker"), "-cores", "1", "-ram", "100",
                 "-discovery-port", str(next_port())], "worker_nofallback")
    try:
        code = lone.p.wait(timeout=12)
    except subprocess.TimeoutExpired:
        code = None
    check("2C no discovery reply and no fallback -> error and exit", code not in (None, 0))
    big.kill()

    print("\n== 3/4A: commands, events, errors")
    cl = Client(c.port, "lordz")
    r = cl.cmd("SUBMIT ls " + F)
    check("submit a command -> OK SUBMITTED", bool(r and r.startswith("OK SUBMITTED")), str(r))
    check("events: RUNNING then COMPLETED",
          cl.wait(r"EVENT Job \d+ RUNNING on Worker", 5) is not None and
          cl.wait(r"EVENT Job \d+ COMPLETED", 8) is not None)

    k = cl.mark()
    cl.cmd("SUBMIT %s %s" % (prog("t_hello"), F))
    check("5B program file sent to worker and run", cl.wait(r"EVENT Job \d+ COMPLETED", 8, k) is not None)
    check("5B job output never appears in the worker's terminal", "OSN_MARKER_HELLO" not in w.text())

    check("bad -prio rejected", (cl.cmd("SUBMIT ls -cores 1 -ram 1 -time 1 -prio 7") or "").startswith("ERR"))
    check("missing flags rejected", (cl.cmd("SUBMIT ls -cores 1") or "").startswith("ERR"))
    check("unknown command rejected", (cl.cmd("FOO") or "").startswith("ERR"))
    check("nodes answers", "Cluster Status" in (cl.cmd("NODES") or ""))

    # 4A: the loop answers while another client floods it.
    flood = Client(c.port, "legz")
    for _ in range(200):
        flood.send("SUBMIT ls -cores 999 -ram 1 -time 1 -prio 3")   # never fits: stays queued
    t0 = time.time()
    r = cl.cmd("NODES", 3)
    check("4A status/nodes answered while another client floods submits",
          r is not None and time.time() - t0 < 2, "took %.1fs" % (time.time() - t0))
    c.stop()

    print("\n== 4A: the 1024-job limit")
    c = Cluster("FIFO")   # no workers, so nothing leaves the queue
    cl = Client(c.port, "kaush")
    for _ in range(1024):
        cl.send("SUBMIT ls -cores 1 -ram 1 -time 1 -prio 1")
    cl.pump(2)
    ok = sum(1 for _, t in cl.lines if t.startswith("OK SUBMITTED"))
    check("1024 submits accepted", ok == 1024, "%d accepted" % ok)
    check("1025th gets ERR QUEUE_FULL", cl.cmd("SUBMIT ls -cores 1 -ram 1 -time 1 -prio 1") == "ERR QUEUE_FULL")
    c.stop()

    print("\n== 4B: FIFO vs PRIORITY, wait-time boost")
    for algo in ("FIFO", "PRIORITY"):
        c = Cluster(algo)
        c.worker(cores=1)
        cl = Client(c.port, "kg")
        cl.cmd("SUBMIT ls -cores 2 -ram 10 -time 5 -prio 2")   # fits nowhere
        r = cl.cmd("SUBMIT ls -cores 1 -ram 10 -time 5 -prio 2")
        jid = r.split()[2] if r else "0"
        ran = cl.wait(r"EVENT Job %s COMPLETED" % jid, 3) is not None
        if algo == "FIFO":
            check("FIFO: job behind one that can't fit stays QUEUED", not ran)
        else:
            check("PRIORITY: skips the job that can't fit", ran)
        c.stop()

    c = Cluster("PRIORITY")
    c.worker(cores=1)
    cl = Client(c.port, "mdot")
    cl.cmd("SUBMIT %s -cores 1 -ram 10 -time 3 -prio 2" % prog("t_sleep"))   # holds the core ~3 s
    a = cl.cmd("SUBMIT ls -cores 1 -ram 10 -time 5 -prio 3").split()[2]
    b = cl.cmd("SUBMIT ls -cores 1 -ram 10 -time 5 -prio 1").split()[2]
    first = cl.wait(r"EVENT Job (%s|%s) RUNNING" % (a, b), 8) or ""
    check("PRIORITY: prio 1 runs before an older prio 3", ("Job %s " % b) in first, first)

    print("     (boost test waits ~25 s)")
    k = cl.mark()
    cl.cmd("SUBMIT %s -cores 1 -ram 10 -time 23 -prio 1" % prog("t_sleep"))
    a = cl.cmd("SUBMIT ls -cores 1 -ram 10 -time 5 -prio 3").split()[2]
    cl.pump(21)
    b = cl.cmd("SUBMIT ls -cores 1 -ram 10 -time 5 -prio 1").split()[2]
    first = cl.wait(r"EVENT Job (%s|%s) RUNNING" % (a, b), 8, k) or ""
    check("PRIORITY: prio 3 job waiting 20 s+ runs before a new prio 1", ("Job %s " % a) in first, first)
    c.stop()

    print("\n== 5A: limits and isolation")
    c = Cluster("FIFO")
    c.worker(cores=1, ram=2000)
    cl = Client(c.port, "lordz")
    k = cl.mark()
    cl.cmd("SUBMIT %s -cores 1 -ram 100 -time 2 -prio 2" % prog("t_sleep", "t_sleep_limit"))
    r = cl.wait(r"EVENT Job \d+ FAILED", 6, k) or ""
    check("time limit: killed after -time", "Wall-clock" in r, r)

    k = cl.mark()
    cl.cmd("SUBMIT %s -cores 1 -ram 64 -time 10 -prio 2" % prog("t_bigmem"))
    r = cl.wait(r"EVENT Job \d+ (FAILED|COMPLETED)", 10, k) or ""
    check("memory limit: 300 MB under -ram 64 fails", "FAILED" in r, r)

    if IS_ROOT:
        k = cl.mark()
        cl.cmd("SUBMIT %s %s" % (prog("t_write_etc"), F))
        r = cl.wait(r"EVENT Job \d+ (FAILED|COMPLETED)", 6, k) or ""
        check("isolation: job runs unprivileged (can't write /etc)", "COMPLETED" in r, r)
    else:
        skip("isolation: job runs unprivileged", "run with sudo to test")
    c.stop()

# ===================================================================
# Milestone 2
# ===================================================================

def m2():
    print("\n== 4C: heartbeats and rescue (about 40 s)")
    c = Cluster("FIFO")
    c.worker(); c.worker()
    cl = Client(c.port, "legz")
    k = cl.mark()
    cl.cmd("SUBMIT %s -cores 1 -ram 10 -time 60 -prio 2" % prog("t_sleep", "t_sleep_rescue"))
    # Kill whichever worker has the job, three times over.
    for attempt in range(1, 4):
        ev = cl.wait(r"RUNNING on Worker (\d+)", 15, k) or ""
        wid = int(re.search(r"Worker (\d+)", ev).group(1)) if ev else 0
        victim = c.worker_by_id(wid)
        if not victim:
            check("job running somewhere (attempt %d)" % attempt, False, ev or "never started")
            break
        k = cl.mark()
        victim.kill()
        c.worker()   # a replacement, so the job has somewhere to go
        if attempt == 1:
            check("SUSPECTED warning after missed heartbeat",
                  cl.wait(r"WARNING: Worker %d SUSPECTED" % wid, 6, k) is not None)
            check("DEAD warning after 3 missed", cl.wait(r"WARNING: Worker %d DEAD" % wid, 8, k) is not None)
            check("job moved back to QUEUED (attempt 1)",
                  cl.wait(r"\(attempt 1\) moved back to QUEUED", 3, k) is not None)
            check("rescued job runs again (attempt 2)",
                  cl.wait(r"\(attempt 2\) RUNNING on Worker", 4, k) is not None)
        elif attempt == 3:
            check("third worker death -> FAILED_PERMANENT",
                  cl.wait(r"FAILED_PERMANENT", 12, k) is not None)
    c.stop()

    c = Cluster("FIFO")
    w = c.worker()
    w.kill(signal.SIGSTOP)
    sus = c.sched.wait_log(r"Worker %d ALIVE -> SUSPECTED" % w.id, 6)
    w.kill(signal.SIGCONT)
    back = c.sched.wait_log(r"Worker %d SUSPECTED -> ALIVE" % w.id, 5)
    check("frozen worker -> SUSPECTED, then back to ALIVE", bool(sus and back))
    c.stop()

    print("\n== 4D: load-aware choice")
    c = Cluster("FIFO")
    c.worker(); c.worker()
    cl = Client(c.port, "kg")
    cl.cmd("SUBMIT ls " + F)
    check("decision logged with the reason it chose that worker",
          c.sched.wait_log(r"-> Worker \d+ \(chosen over \d+", 5) is not None)
    c.stop()

    print("\n== 6: streaming logs")
    c = Cluster("FIFO")
    c.worker()
    cl = Client(c.port, "mdot")
    jid = cl.cmd("SUBMIT %s %s" % (prog("t_chatty"), F)).split()[2]
    cl.wait(r"RUNNING", 5)
    k = cl.mark()
    cl.send("LOGS %s -f" % jid)
    end = cl.wait(r"^LOGEND %s -- " % jid, 10, k)
    data = [(t, x) for t, x in cl.lines[k:] if x.startswith("DATA %s" % jid)]
    spread = data[-1][0] - data[0][0] if len(data) > 1 else 0
    check("logs -f streams output live (not all at the end)",
          len(data) >= 3 and spread > 1.0, "%d chunks over %.1fs" % (len(data), spread))
    check("follow ends with a footer when the job finishes", end is not None)

    k = cl.mark()
    cl.send("LOGS %s" % jid)
    cl.wait(r"^LOGEND %s$" % jid, 3, k)
    check("plain logs shows saved output", any("tick 6" in x for _, x in cl.lines[k:]))

    jid = cl.cmd("SUBMIT %s %s" % (prog("t_chatty"), F)).split()[2]
    cl.wait(r"Job %s RUNNING" % jid, 5)
    cl.send("LOGS %s -f" % jid); cl.pump(1)
    k = cl.mark()
    cl.send("UNFOLLOW %s" % jid)
    check("UNFOLLOW (Ctrl+C) stops the follow", cl.wait(r"^LOGEND %s$" % jid, 3, k) is not None)
    c.stop()

    print("\n== 5C: cancel")
    c = Cluster("FIFO")
    c.worker(cores=1)
    cl = Client(c.port, "lordz")
    other = Client(c.port, "kaush")
    run = cl.cmd("SUBMIT %s -cores 1 -ram 10 -time 60 -prio 2" % prog("t_sleep", "t_sleep_cancel")).split()[2]
    cl.wait(r"Job %s RUNNING" % run, 5)
    q = cl.cmd("SUBMIT ls -cores 1 -ram 10 -time 5 -prio 2").split()[2]
    check("other users can't cancel your job", (other.cmd("CANCEL " + run) or "").startswith("ERR"))
    check("cancel a QUEUED job", (cl.cmd("CANCEL " + q) or "").startswith("OK"))
    k = cl.mark()
    check("cancel a RUNNING job", (cl.cmd("CANCEL " + run) or "").startswith("OK"))
    check("cancel event sent", cl.wait(r"Job %s RUNNING -> CANCELLED" % run, 3, k) is not None)
    time.sleep(1.5)
    left = subprocess.run(["pgrep", "-f", "t_sleep_cancel"], capture_output=True).stdout.strip()
    check("cancelled job's process is gone", not left)
    check("its core is free again", re.search(r"\b1 / 1\b", cl.cmd("NODES") or "") is not None)
    c.stop()

    print("\n== 5D/5E: telemetry and crash diagnosis (Sana's job runner)")
    c = Cluster("FIFO")
    c.worker(cores=1, ram=2000)
    cl = Client(c.port, "legz")
    jid = cl.cmd("SUBMIT %s -cores 1 -ram 1000 -time 20 -prio 2" % prog("t_leak")).split()[2]
    cl.wait(r"Job %s RUNNING" % jid, 5); time.sleep(3)
    r1 = re.search(r"Current RAM: (\d+)MB", cl.cmd("STATUS " + jid) or "")
    time.sleep(3)
    r2 = re.search(r"Current RAM: (\d+)MB", cl.cmd("STATUS " + jid) or "")
    a, b = (int(r1.group(1)) if r1 else 0), (int(r2.group(1)) if r2 else 0)
    check("status shows RAM climbing for a leaking job", 0 < a < b, "%dMB then %dMB" % (a, b))
    cl.wait(r"Job %s (COMPLETED|FAILED)" % jid, 10)

    cases = [("t_segv", r"signal 11.*SIGSEGV"), ("t_fpe", r"signal 8.*SIGFPE"),
             ("t_exit3", r"code 3"), ("no_such_command_xyz", r"code 127"),
             ("t_sleep", r"Wall-clock timeout exceeded")]
    for name, want in cases:
        path = prog(name, name + "_diag") if name.startswith("t_") else name
        k = cl.mark()
        cl.cmd("SUBMIT %s -cores 1 -ram 100 -time 2 -prio 2" % path)
        r = cl.wait(r"Job \d+ FAILED", 6, k) or ""
        check("diagnosis for %s" % name, re.search(want, r) is not None, r)
    c.stop()

    print("\n== 9: draining")
    c = Cluster("FIFO")
    w = c.worker(stdin=subprocess.PIPE)
    cl = Client(c.port, "mdot")
    cl.cmd("SUBMIT %s %s" % (prog("t_chatty"), F))
    cl.wait(r"RUNNING", 5)
    w.p.stdin.write(b"drain\n"); w.p.stdin.flush()
    check("scheduler marks the worker DRAINING",
          c.sched.wait_log(r"Worker %d \w+ -> DRAINING" % w.id, 3) is not None)
    q = cl.cmd("SUBMIT ls " + F).split()[2]
    check("a DRAINING worker gets no new jobs", cl.wait(r"Job %s RUNNING" % q, 2) is None)
    check("worker finishes its job, then exits", w.wait_log(r"Drain complete", 8) is not None)
    time.sleep(0.5)
    check("drained worker leaving is not a failure",
          c.sched.wait_log(r"finished draining", 3) is not None and not w.alive())

    w2 = c.worker()
    w2.kill(signal.SIGINT)
    check("Ctrl+C drains the same way", w2.wait_log(r"Drain complete", 5) is not None)
    c.stop()

# ===================================================================
# Milestone 3
# ===================================================================

def compile_big(name, tag):
    # A ~0.7 MB program; tag changes its bytes, so its hash changes too.
    src = os.path.join(WORK, name + ".c")
    with open(src, "w") as f:
        f.write('#include <stdio.h>\nstatic const char pad[700000] = { %d };\n'
                'int main(void) { printf("%s %%d\\n", pad[0]); return 0; }\n' % (len(tag) + 1, tag))
    subprocess.run(["cc", "-O0", "-o", os.path.join(WORK, name), src], check=True)
    return os.path.join(WORK, name)

def run_and_wait(cl, path, timeout=10):
    k = cl.mark()
    r = cl.cmd("SUBMIT %s %s" % (path, F)) or ""
    jid = r.split()[2] if r.startswith("OK SUBMITTED") else "0"
    ev = cl.wait(r"Job %s (COMPLETED|FAILED)" % jid, timeout, k) or ""
    return jid, ev

def m3():
    print("\n== 13: executable caching")
    c = Cluster("FIFO")
    w = c.worker()
    cl = Client(c.port, "kg")
    hello = prog("t_hello", "t_cache_hello")
    jid, ev = run_and_wait(cl, hello)
    check("first run: full transfer", "COMPLETED" in ev and
          re.search(r"Job %s: sent .*t_cache_hello \(\d+ bytes, sha1" % jid, c.sched.text()) is not None, ev)
    jid, ev = run_and_wait(cl, hello)
    check("second run: cache hit, nothing sent", "COMPLETED" in ev and
          re.search(r"Job %s: .*t_cache_hello already cached \(sha1 .*\) on Worker %d, not sending" % (jid, w.id),
                    c.sched.text()) is not None, ev)

    chg = compile_big("t_cache_change", "first")
    run_and_wait(cl, chg)
    time.sleep(1.1)   # make sure the modification time moves on
    compile_big("t_cache_change", "secnd")   # same name and length, one word different
    jid, ev = run_and_wait(cl, chg)
    check("one byte changed: new hash, full transfer",
          re.search(r"Job %s: sent .*t_cache_change" % jid, c.sched.text()) is not None, ev)

    for f in os.listdir(w.cache_dir):
        if f.endswith("_t_cache_hello"):
            os.remove(os.path.join(w.cache_dir, f))
    jid, ev = run_and_wait(cl, hello)
    status = cl.cmd("STATUS " + jid) or ""
    check("cached file deleted: re-sent and the job still completes",
          "COMPLETED" in ev and re.search(r"Job %s: Worker %d no longer has" % (jid, w.id), c.sched.text()) is not None, ev)
    check("a cache miss doesn't count as a failed attempt", "Attempts" not in status, status)

    jid, ev = run_and_wait(cl, "ls")
    check("PATH command (ls): nothing sent or cached",
          "COMPLETED" in ev and re.search(r"Job %s: (sent|.*already cached)" % jid, c.sched.text()) is None)
    c.stop()

    print("\n== 13: preferring the worker that has it")
    c = Cluster("FIFO")
    w1 = c.worker(); w2 = c.worker()
    cl = Client(c.port, "lordz")
    prog_a = prog("t_hello", "t_cache_pref")
    jid, _ = run_and_wait(cl, prog_a)
    m = re.search(r"Job %s -> Worker (\d+)" % jid, c.sched.text())
    has = int(m.group(1)) if m else 0
    jid, _ = run_and_wait(cl, prog_a)
    check("both idle: the worker with it cached wins",
          re.search(r"Job %s -> Worker %d \(chosen over \d+: binary cached vs not cached, both idle\)" % (jid, has),
                    c.sched.text()) is not None)

    c.stop()

    # Cached worker busy, other idle: the idle one must win. 2-core workers, so a
    # busy worker can still technically fit the job.
    c = Cluster("FIFO")
    c.worker(cores=2); c.worker(cores=2)
    cl = Client(c.port, "lordz")
    jid, _ = run_and_wait(cl, prog_a)
    has = int(re.search(r"Job %s -> Worker (\d+)" % jid, c.sched.text()).group(1))

    def start_blocker(name):
        k = cl.mark()
        r = cl.cmd("SUBMIT %s -cores 1 -ram 10 -time 60 -prio 2" % prog("t_sleep", name)) or ""
        ev = cl.wait(r"RUNNING on Worker (\d+)", 5, k) or ""
        return r.split()[2], int(re.search(r"Worker (\d+)", ev).group(1))

    b1, on1 = start_blocker("t_cache_busy1")
    if on1 != has:
        # The blocker went to the other worker. A second one goes to the idle
        # caching worker; then cancelling the first leaves only the caching one busy.
        start_blocker("t_cache_busy2")
        cl.cmd("CANCEL " + b1)
        time.sleep(0.5)
    jid, _ = run_and_wait(cl, prog_a)
    check("cached worker busy, other idle: the idle one wins",
          re.search(r"Job %s -> Worker \d+ \(chosen over %d: idle vs busy\)" % (jid, has),
                    c.sched.text()) is not None)
    c.stop()

    print("\n== 13: cache size limit (OSN_CACHE_SIZE_MB=2) and restart")
    c = Cluster("FIFO")
    cache = os.path.join(WORK, "cache_lru")
    w = c.worker(cache_dir=cache, cache_mb=2)
    cl = Client(c.port, "mdot")
    a, b, cc = compile_big("t_lru_a", "aaaa"), compile_big("t_lru_b", "bbbb"), compile_big("t_lru_c", "cccc")
    for p_ in (a, b, a, cc):
        run_and_wait(cl, p_)
        time.sleep(0.2)
    log = w.text()
    check("A, B, A, C: B is evicted, not A",
          re.search(r"evicted t_lru_b", log) is not None and re.search(r"evicted t_lru_a", log) is None,
          " / ".join(l for l in log.splitlines() if "evicted" in l) or "no eviction logged")
    jid, ev = run_and_wait(cl, b)
    check("B again needs a full transfer", re.search(r"Job %s: sent .*t_lru_b" % jid, c.sched.text()) is not None)

    w.kill(); time.sleep(0.5)
    w2 = c.worker(cache_dir=cache, cache_mb=2)
    found = c.sched.wait_log(r"Worker %d has (\d+) program\(s\) cached" % w2.id, 5)
    check("restarted worker reports what it still has", bool(found and int(found.group(1)) > 0))
    jid, ev = run_and_wait(cl, cc, 20)   # waits for the dead worker to be declared DEAD
    check("after restart: cache hit on the new worker ID",
          re.search(r"Job %s: .*t_lru_c already cached .* on Worker %d" % (jid, w2.id), c.sched.text()) is not None, ev)
    c.stop()

def m3_quota():
    # Two 2-core workers (4 cores in total), since workers can't claim more
    # cores than the machine has.
    print("\n== 11: fair-share quotas")
    sleep = prog("t_sleep", "t_quota_sleep")
    def sub(cl, cores, prio=2):
        r = cl.cmd("SUBMIT %s -cores %d -ram 10 -time 60 -prio %d" % (sleep, cores, prio)) or ""
        return r.split()[2] if len(r.split()) > 2 else "?"
    def running(cl, jid):
        return cl.wait(r"Job %s RUNNING" % jid, 5) is not None
    def cluster(algo="FIFO"):
        c = Cluster(algo)
        c.worker(cores=2); c.worker(cores=2)
        return c, Client(c.port, "mdot"), Client(c.port, "kaush")

    # The spec's example: mdot holds 3 of 4 cores and queues a 2-core job that
    # fits nowhere. Under plain FIFO that would block kaush's 1-core job.
    c, md, kg = cluster()
    for n in (2, 1):
        running(md, sub(md, n))
    queued = sub(md, 2)
    small = sub(kg, 1)
    check("over quota: the other user's job runs", running(kg, small))
    time.sleep(2.5)   # a few more scheduling passes
    skips = re.findall(r"Skipping Job %s \(user mdot, quota exceeded\) in favor of Job %s \(user kaush\)" % (queued, small),
                       c.sched.text())
    check("skip logged once, not on every tick", len(skips) == 1, "%d times" % len(skips))
    c.stop()

    # PRIORITY: the cluster is full, both users queue a 1-core job (mdot's is
    # more urgent), then one core frees up. kaush's job must get it.
    c, md, kg = cluster("PRIORITY")
    for n in (2, 1):
        running(md, sub(md, n, 3))
    hold = sub(kg, 1)
    running(kg, hold)
    urgent = sub(md, 1, 1)
    low = sub(kg, 1, 3)
    time.sleep(0.5)
    kg.cmd("CANCEL " + hold)
    check("skip holds even over a higher-priority job",
          running(kg, low) and re.search(r"Skipping Job %s \(user mdot" % urgent, c.sched.text()) is not None)
    c.stop()

    # Exactly 50% isn't over quota.
    c, md, kg = cluster()
    running(md, sub(md, 2))
    b = sub(md, 1)
    sub(kg, 1)
    check("exactly 50%: not over quota", running(md, b) and "Skipping Job %s" % b not in c.sched.text())
    c.stop()

    # Over quota, but nobody else is waiting: nothing changes.
    c, md, kg = cluster()
    for n in (2, 1):
        running(md, sub(md, n))
    b = sub(md, 1)
    check("over quota but no one else waiting: runs as normal",
          running(md, b) and "Skipping" not in c.sched.text())
    c.stop()

def m1_paths():
    # The real client sends absolute paths, and those often contain spaces.
    print("\n== 3: program paths with spaces")
    d = os.path.join(WORK, "Course Project")
    os.makedirs(d, exist_ok=True)
    os.chmod(d, 0o755)
    path = os.path.join(d, "t_hello")
    shutil.copy(prog("t_hello"), path)
    c = Cluster("FIFO")
    c.worker()
    cl = Client(c.port, "kg")
    jid, ev = run_and_wait(cl, path)
    check("submit with a space in the path runs it", "COMPLETED" in ev, ev)
    c.stop()

def submit_id(cl, line):
    r = cl.cmd(line) or ""
    return r.split()[2] if r.startswith("OK SUBMITTED") else "?"

def m3_preempt():
    # 64 MB, not 10: a sanitizer build makes even a sleeping job bigger than 10 MB.
    print("\n== 10: preemptible jobs")
    sleep = prog("t_sleep", "t_preempt_sleep")
    c = Cluster("PRIORITY")
    w = c.worker(cores=2)
    md, lz = Client(c.port, "mdot"), Client(c.port, "lordz")
    older = submit_id(md, "SUBMIT %s -cores 1 -ram 64 -time 60 -prio 3 -preemptible" % sleep)
    newer = submit_id(md, "SUBMIT %s -cores 1 -ram 64 -time 60 -prio 3 -preemptible" % sleep)
    for j in (older, newer):
        md.wait(r"Job %s RUNNING" % j, 5)
    k = md.mark()
    urgent = submit_id(lz, "SUBMIT %s -cores 1 -ram 64 -time 60 -prio 1" % sleep)
    check("priority 1 job runs by preempting", lz.wait(r"Job %s RUNNING on Worker %d" % (urgent, w.id), 5) is not None)
    log = c.sched.text()
    check("among equal priorities, the newest is the victim",
          re.search(r"Preempting Job %s .* for priority 1 Job %s" % (newer, urgent), log) is not None and
          "Preempting Job %s " % older not in log)
    check("victim's owner is told and it goes back to QUEUED",
          md.wait(r"Job %s was preempted .* moved back to QUEUED" % newer, 3, k) is not None and
          "Job %s RUNNING -> QUEUED" % newer in log)
    st = md.cmd("STATUS " + newer) or ""
    check("preemption doesn't use up an attempt", "[QUEUED]" in st and "Attempts" not in st, st)
    lz.cmd("CANCEL " + urgent)
    check("victim runs again once the cores are free", md.wait(r"Job %s RUNNING" % newer, 5, k) is not None)
    c.stop()

    # Lowest priority goes first, and only as many as needed.
    c = Cluster("PRIORITY")
    w = c.worker(cores=3)
    md, lz = Client(c.port, "mdot"), Client(c.port, "lordz")
    p2 = submit_id(md, "SUBMIT %s -cores 1 -ram 64 -time 60 -prio 2 -preemptible" % sleep)
    p3 = submit_id(md, "SUBMIT %s -cores 1 -ram 64 -time 60 -prio 3 -preemptible" % sleep)
    plain = submit_id(md, "SUBMIT %s -cores 1 -ram 64 -time 60 -prio 3" % sleep)
    for j in (p2, p3, plain):
        md.wait(r"Job %s RUNNING" % j, 5)
    urgent = submit_id(lz, "SUBMIT %s -cores 1 -ram 64 -time 60 -prio 1" % sleep)
    lz.wait(r"Job %s RUNNING" % urgent, 5)
    log = c.sched.text()
    check("lowest priority (highest number) preempted first, and only one",
          "Preempting Job %s " % p3 in log and "Preempting Job %s " % p2 not in log and
          "Preempting Job %s " % plain not in log)
    big = submit_id(lz, "SUBMIT %s -cores 3 -ram 64 -time 60 -prio 1" % sleep)
    time.sleep(2)
    st = lz.cmd("STATUS " + big) or ""
    check("not enough preemptible cores: nothing is killed, job waits",
          "[QUEUED]" in st and "Preempting Job %s " % p2 not in c.sched.text(), st)
    c.stop()

def m3_cron():
    print("\n== 12: recurring (cron) jobs")
    hello = prog("t_hello", "t_cron_hello")
    c = Cluster("FIFO")
    c.worker()
    cl = Client(c.port, "legz")
    k = cl.mark()
    r = cl.cmd("SUBMIT %s -cores 1 -ram 10 -time 5 -prio 2 -every 2" % hello) or ""
    check("-every registers a template with its own ID", r.startswith("OK CRON 1 2"), r)
    check("first copy goes in immediately", cl.wait(r"Cron 1 injected Job \d+ \(run #1\)", 2, k) is not None)
    check("then one every 2 s", cl.wait(r"Cron 1 injected Job \d+ \(run #3\)", 6, k) is not None)
    lst = cl.cmd("CRONS") or ""
    check("crons lists id, interval, runs, user and command",
          re.search(r"^1\s+2s\s+\d+\s+active\s+legz\s+.*t_cron_hello", lst, re.M) is not None, lst)
    r = cl.cmd("CANCEL_CRON 1") or ""
    check("cancel-cron stops it", r.startswith("OK Cron 1 cancelled"), r)
    k = cl.mark()
    time.sleep(3)
    check("no copies after cancel-cron", cl.wait(r"Cron 1 injected", 0.1, k) is None)
    check("cancelling again is a clear error", (cl.cmd("CANCEL_CRON 1") or "").startswith("ERR Cron 1 is already cancelled"))
    check("unknown cron ID is a clear error", (cl.cmd("CANCEL_CRON 42") or "").startswith("ERR No cron template"))
    r = cl.cmd("SUBMIT %s -cores 1 -ram 10 -time 5 -prio 2 -every 2 -depends-on 1" % hello) or ""
    check("-every with -depends-on is refused", r.startswith("ERR"), r)
    c.stop()

def m4():
    print("\n== 14: checkpoints and live migration")
    c = Cluster("FIFO")
    w1, w2 = c.worker(), c.worker()
    cl = Client(c.port, "legz")
    k = cl.mark()
    jid = submit_id(cl, "SUBMIT %s -cores 1 -ram 100 -time 60 -prio 2" % prog("t_ckpt", "t_ckpt_mig"))
    ev = cl.wait(r"Job %s RUNNING on Worker (\d+)" % jid, 5, k) or ""
    first = int(re.search(r"Worker (\d+)", ev).group(1)) if ev else 0
    c.sched.wait_log(r"Job %s checkpoint #5 saved" % jid, 10)
    st = cl.cmd("STATUS " + jid) or ""
    check("status shows the latest checkpoint", re.search(r"Checkpoint: #\d+ \(\d+ bytes, \d+s ago\)", st) is not None, st)
    cl.send("LOGS %s -f" % jid)
    r = cl.cmd("MIGRATE " + jid) or ""
    check("migrate says where it resumes from",
          re.search(r"OK Migrating Job %s off Worker %d\. It will resume from checkpoint #\d+" % (jid, first), r) is not None, r)
    check("job stops and goes back to QUEUED",
          cl.wait(r"Job %s stopped on Worker %d and moved back to QUEUED; it resumes from checkpoint #\d+" % (jid, first), 5, k) is not None)
    ev = cl.wait(r"Job %s RUNNING on Worker (\d+)" % jid, 5, k + 1) or ""
    # The first RUNNING event was before the migrate; find the latest one.
    runs = [t for _, t in cl.lines[k:] if re.search(r"Job %s RUNNING on Worker" % jid, t)]
    check("it restarts on the other worker", len(runs) >= 2 and "Worker %d" % first not in runs[-1], " / ".join(runs))
    done = cl.wait(r"Job %s COMPLETED" % jid, 15, k)
    out = "".join(t[len("DATA %s " % jid):] for _, t in cl.lines[k:] if t.startswith("DATA %s " % jid))
    resumed = [int(n) for n in re.findall(r"started at step (\d+)", out)]
    check("it resumes from its checkpoint, not from 0", len(resumed) >= 2 and resumed[-1] > 0,
          "starts: %s" % resumed)
    st = cl.cmd("STATUS " + jid) or ""
    check("migration doesn't use up an attempt", done is not None and "Attempts" not in st, st)
    check("migrate on a job that isn't RUNNING is a clear error",
          (cl.cmd("MIGRATE " + jid) or "").startswith("ERR Job %s is COMPLETED, not RUNNING" % jid))
    check("migrate on an unknown job is a clear error", (cl.cmd("MIGRATE 999") or "").startswith("ERR No job"))
    c.stop()

    print("\n== 14: worker dies, job resumes elsewhere")
    c = Cluster("FIFO")
    c.worker(); c.worker()
    cl = Client(c.port, "legz")
    k = cl.mark()
    name = "t_ckpt_die"
    jid = submit_id(cl, "SUBMIT %s -cores 1 -ram 100 -time 60 -prio 2" % prog("t_ckpt", name))
    ev = cl.wait(r"Job %s RUNNING on Worker (\d+)" % jid, 5, k) or ""
    victim = c.worker_by_id(int(re.search(r"Worker (\d+)", ev).group(1))) if ev else None
    c.sched.wait_log(r"Job %s checkpoint #4 saved" % jid, 10)
    if victim:
        victim.kill()
        subprocess.run(["pkill", "-9", "-f", name], capture_output=True)   # its orphaned job
    cl.send("LOGS %s -f" % jid)
    ev = cl.wait(r"Job %s \(attempt 2\) RUNNING on Worker" % jid, 12, k)
    check("rescued after the dead-worker timeout", ev is not None)
    cl.wait(r"Job %s COMPLETED" % jid, 15, k)
    out = "".join(t for _, t in cl.lines[k:] if t.startswith("DATA %s " % jid))
    starts = [int(n) for n in re.findall(r"started at step (\d+)", out)]
    check("rescued job resumes from its last checkpoint", bool(starts) and starts[-1] > 0, "starts: %s" % starts)
    c.stop()

# ===================================================================

def main():
    which = sys.argv[1] if len(sys.argv) > 1 else ""
    if which not in ("m1", "m2", "m3", "m4"):
        print("usage: python3 tests/check.py m1|m2|m3|m4")
        sys.exit(2)
    for b in ("scheduler", "worker"):
        if not os.path.exists(os.path.join(BIN, b)):
            print("bin/%s not found: run make first" % b)
            sys.exit(2)
    if not IS_ROOT:
        print("note: not running as root, so isolation checks are skipped")
    # Any worker started without its own cache folder uses this one, so
    # nothing ever writes a cache/ folder into the repo.
    os.environ["OSN_CACHE_DIR"] = os.path.join(WORK, "cache_default")
    build_programs()
    # Workers are SIGKILLed when a test cluster stops, so jobs still running then
    # leave /tmp/osn_job_<id> behind. Remove only the ones this run created.
    jobdirs_before = set(os.listdir("/tmp"))
    try:
        {"m1": lambda: (m1(), m1_paths()), "m2": m2, "m3": lambda: (m3(), m3_quota(), m3_preempt(), m3_cron()),
         "m4": m4}[which]()
    finally:
        for p in procs:
            p.kill()
        subprocess.run(["pkill", "-f", WORK], capture_output=True)   # leftover test jobs
        for name in set(os.listdir("/tmp")) - jobdirs_before:
            if re.match(r"osn_job_\d+$", name):
                shutil.rmtree(os.path.join("/tmp", name), ignore_errors=True)
    counts = {t: sum(1 for r, _ in results if r == t) for t in ("PASS", "FAIL", "SKIP")}
    print("\n%d passed, %d failed, %d skipped. Logs: %s" % (counts["PASS"], counts["FAIL"], counts["SKIP"], WORK))
    sys.exit(1 if counts["FAIL"] else 0)

if __name__ == "__main__":
    main()