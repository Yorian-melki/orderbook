#!/usr/bin/env python3
"""Run a feed_handler bench N times and report the median (and worst) of each
latency percentile and of the throughput lines.

One paced run on a laptop is at the mercy of the OS scheduler: a single 10 ms
preemption of the consumer thread moves p99 by 1000x. So every number we
publish is the median over N independent processes, with the worst run shown
next to it.

usage: scripts/latency_runs.py N ./build/feed_handler bench FILE RATE [RATE ...]
"""
import re
import statistics
import subprocess
import sys

n = int(sys.argv[1])
cmd = sys.argv[2:]
lat = {}   # name -> field -> [values]
thr = {}   # name -> [median Mmsg/s per run]
os_ = {}   # rate -> [ctx switches]
for i in range(n):
    out = subprocess.run(cmd, capture_output=True, text=True, check=True).stdout
    for m in re.finditer(r"^LATENCY (\S+)\s+n=\d+ (.*) ns$", out, re.M):
        d = lat.setdefault(m.group(1), {})
        for k, v in re.findall(r"(\S+)=([\d.]+)", m.group(2)):
            d.setdefault(k, []).append(float(v))
    for m in re.finditer(r"^THROUGHPUT (\S+)\s+.*median=([\d.]+)", out, re.M):
        thr.setdefault(m.group(1), []).append(float(m.group(2)))
    for m in re.finditer(r"^PACED target=([\d.]+).*involuntary_ctx_switches=(\d+)", out, re.M):
        os_.setdefault(m.group(1), []).append(int(m.group(2)))
    print(f"run {i + 1}/{n} done", file=sys.stderr)

print(f"RUNS {n}  cmd: {' '.join(cmd)}")
for name, v in thr.items():
    print(f"THROUGHPUT {name:<14} median_of_runs={statistics.median(v):7.2f}  "
          f"min={min(v):.2f} max={max(v):.2f} Mmsg/s")
fields = ["p50", "p90", "p99", "p99.9", "p99.99", "max"]
for name, d in lat.items():
    med = "  ".join(f"{f}={statistics.median(d[f]):.0f}" for f in fields)
    worst = "  ".join(f"{f}={max(d[f]):.0f}" for f in fields)
    print(f"LATENCY {name:<22} median_of_runs: {med} ns")
    print(f"LATENCY {name:<22} worst_run:      {worst} ns")
for rate, v in os_.items():
    print(f"OS paced@{rate}M involuntary_ctx_switches per run: {v}")
