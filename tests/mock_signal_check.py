#!/usr/bin/env python3
"""Check that Ctrl+C stops a client's log-follow request without exiting."""
import signal
import subprocess
import sys
import time

if len(sys.argv) != 3:
    raise SystemExit("usage: mock_signal_check.py TCP_PORT DISCOVERY_PORT")

tcp_port, discovery_port = sys.argv[1:3]
client = subprocess.Popen(
    ["./bin/client", "127.0.0.1", tcp_port, "-user", "mock_signal",
     "-discovery-port", discovery_port],
    stdin=subprocess.PIPE,
    stdout=subprocess.PIPE,
    stderr=subprocess.STDOUT,
    text=True,
)
try:
    assert client.stdin is not None
    client.stdin.write("logs 77 -f\n")
    client.stdin.flush()
    time.sleep(0.65)
    client.send_signal(signal.SIGINT)
    time.sleep(0.25)
    client.stdin.write("nodes\nexit\n")
    client.stdin.flush()
    output, _ = client.communicate(timeout=8)
    if "-- Follow stopped by user --" not in output:
        print("FAIL: Ctrl+C did not send UNFOLLOW")
        print(output)
        raise SystemExit(1)
    if "Cluster Status (mock scheduler)" not in output:
        print("FAIL: client did not resume command processing after follow")
        print(output)
        raise SystemExit(1)
    print("PASS: Ctrl+C stops log follow without exiting client")
finally:
    if client.poll() is None:
        client.kill()
        client.wait()
