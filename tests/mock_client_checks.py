#!/usr/bin/env python3
"""Integration checks for the client against the bundled mock scheduler."""
from __future__ import annotations

import signal
import socket
import subprocess
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MOCK = ROOT / "bin" / "mock_sched"
CLIENT = ROOT / "bin" / "client"


def free_port() -> int:
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return int(sock.getsockname()[1])


def check(name: str, condition: bool, detail: str = "") -> None:
    if not condition:
        raise AssertionError(f"FAIL: {name}" + (f" ({detail})" if detail else ""))
    print(f"PASS: {name}")


def main() -> int:
    tcp_port = free_port()
    discovery_port = free_port()
    server = subprocess.Popen(
        [str(MOCK), str(tcp_port), "-discovery-port", str(discovery_port)],
        cwd=ROOT,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    try:
        time.sleep(0.2)
        if server.poll() is not None:
            raise RuntimeError("mock scheduler exited during startup")

        commands = "\n".join([
            "nodes",
            "submit ls -cores 1 -ram 64 -time 5 -prio 1",
            "status 1",
            "logs 1",
            "logs 2 -f",
            "migrate 1",
            "crons",
            "cancel-cron 1",
            "submit ls -cores 1 -ram 64 -time 5 -prio 2 -every 30",
            "crons",
            "cancel-cron 1",
            "cancel-cron 1",
            "exit",
            "",
        ])
        result = subprocess.run(
            [str(CLIENT), "127.0.0.1", str(tcp_port), "-user", "mock_test",
             "-discovery-port", str(discovery_port)],
            cwd=ROOT,
            input=commands,
            text=True,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            timeout=12,
            check=False,
        )
        output = result.stdout
        check("mock client exits successfully", result.returncode == 0, output[-1000:])
        for name, marker in [
            ("mock nodes response", "Cluster Status (mock scheduler)"),
            ("submit response", "Job ID assigned: 1"),
            ("status response", "Job 1 [QUEUED]"),
            ("plain logs raw payload", "Mock output for job 1"),
            ("follow streams live chunks", "Mock live chunk 1 for job 2"),
            ("follow completion footer", "Job 2 finished (MOCK)"),
            ("asynchronous event during follow", "Mock scheduler periodic event"),
            ("migrate reply shown", "[Client] Migrating Job 1 off Worker 1001"),
            ("crons response", "Recurring jobs (mock): none"),
            ("cancel-cron response", "No mock cron job with ID 1"),
            ("submit -every shows the cron ID", "Recurring job registered. Cron ID assigned: 1 (every 30 s)"),
            ("crons lists the template", "active     mock_test"),
            ("cancel-cron of a live template", "[Client] Cron 1 cancelled"),
            ("cancel-cron twice is an error", "Error: Cron 1 is already cancelled"),
        ]:
            check(name, marker in output, output[-1000:])

        # Ctrl+C must stop only the follow request and let the client continue.
        following = subprocess.Popen(
            [str(CLIENT), "127.0.0.1", str(tcp_port), "-user", "mock_signal",
             "-discovery-port", str(discovery_port)],
            cwd=ROOT,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        try:
            assert following.stdin is not None
            following.stdin.write("logs 77 -f\n")
            following.stdin.flush()
            time.sleep(0.65)
            following.send_signal(signal.SIGINT)
            time.sleep(0.25)
            following.stdin.write("nodes\nexit\n")
            following.stdin.flush()
            follow_output, _ = following.communicate(timeout=8)
            check("Ctrl+C stops follow without exiting client",
                  "-- Follow stopped by user --" in follow_output and
                  "Cluster Status (mock scheduler)" in follow_output,
                  follow_output[-1000:])
        finally:
            if following.poll() is None:
                following.kill()
                following.wait()

        return 0
    finally:
        if server.poll() is None:
            server.terminate()
            try:
                server.wait(timeout=2)
            except subprocess.TimeoutExpired:
                server.kill()
                server.wait(timeout=2)


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as exc:
        print(f"FAIL: {exc}")
        raise SystemExit(1)
