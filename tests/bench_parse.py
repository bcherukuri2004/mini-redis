"""How much server CPU one big command costs when it arrives in many small
pieces. Run inside the Linux container:

    python3 tests/bench_parse.py [--binary PATH] [--quick] [--out FILE]

The command is DEL with N arguments (each one byte long). It is sent in
4,096 byte pieces with a short pause after each, so the server reads it one
piece at a time, the way a slow client would deliver it. The number reported
is the CPU time the server process used from the first piece to the reply,
read from /proc. For comparison the same command is also sent all at once.

The server runs on core 0 and this script on core 1. Each number is the
median of RUNS runs."""
import argparse
import json
import os
import socket
import statistics
import subprocess
import time

from helpers import ROOT, free_port

RUNS = 3
PIECE = 4096
PAUSE = 0.0005
PIN = os.path.exists("/usr/bin/taskset")
TICK = os.sysconf("SC_CLK_TCK")


def cpu_seconds(pid):
    """User plus system CPU time of a process, from /proc/PID/stat."""
    with open("/proc/%d/stat" % pid) as f:
        fields = f.read().rsplit(")", 1)[1].split()
    return (int(fields[11]) + int(fields[12])) / TICK


def command(n):
    return b"*%d\r\n$3\r\nDEL\r\n" % n + b"$1\r\nx\r\n" * (n - 1)


def one_run(binary, n, pieces):
    port = free_port()
    argv = (["taskset", "-c", "0"] if PIN else []) + [binary, "--port", str(port)]
    proc = subprocess.Popen(argv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        deadline = time.time() + 10
        while True:
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=0.2)
                break
            except OSError:
                if time.time() > deadline:
                    raise
                time.sleep(0.02)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        sock.settimeout(600)
        data = command(n)
        before = cpu_seconds(proc.pid)
        start = time.perf_counter()
        if pieces:
            for i in range(0, len(data), PIECE):
                sock.sendall(data[i:i + PIECE])
                time.sleep(PAUSE)
        else:
            sock.sendall(data)
        reply = sock.recv(64)
        wall = time.perf_counter() - start
        used = cpu_seconds(proc.pid) - before
        assert reply == b":0\r\n", reply
        sock.close()
        return used, wall
    finally:
        proc.terminate()
        proc.wait()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default=os.path.join(ROOT, "mini-redis"))
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--out")
    opts = ap.parse_args()
    if PIN:
        os.sched_setaffinity(0, {1})
    sizes = [10_000, 100_000] if opts.quick else [10_000, 100_000, 1_000_000]
    results = []
    for n in sizes:
        for pieces in (True, False):
            runs = [one_run(opts.binary, n, pieces) for _ in range(RUNS)]
            row = {
                "arguments": n,
                "bytes": len(command(n)),
                "sent": "in %d byte pieces" % PIECE if pieces else "all at once",
                "server_cpu_s": round(statistics.median(r[0] for r in runs), 3),
                "wall_s": round(statistics.median(r[1] for r in runs), 3),
            }
            results.append(row)
            print("%9d args, %-22s server CPU %8.3f s, wall %8.3f s"
                  % (n, row["sent"], row["server_cpu_s"], row["wall_s"]), flush=True)
    if opts.out:
        with open(opts.out, "w") as f:
            json.dump({"binary": opts.binary, "runs": RUNS, "results": results}, f, indent=2)


if __name__ == "__main__":
    main()
