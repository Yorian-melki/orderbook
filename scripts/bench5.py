"""Run the benchmark binary K times (separate processes) and summarise.

For each scenario: the K per-run medians, their median (median-of-medians)
and their spread (min..max), plus the same for the per-run means.
Usage: python3 scripts/bench5.py ./build/benchmark 5
"""
import re
import statistics
import subprocess
import sys

binary, runs = sys.argv[1], int(sys.argv[2])
pat = re.compile(r"RESULT (\w+)\s+median_ns_per_op=([\d.]+) mean_ns_per_op=([\d.]+)")
med, mean = {}, {}
for r in range(runs):
    out = subprocess.run([binary], check=True, capture_output=True, text=True).stdout
    for line in out.splitlines():
        if line.startswith(("CLOCK", "RESULT", "CHECKS")):
            print(f"run {r + 1}: {line}")
        m = pat.match(line)
        if m:
            med.setdefault(m[1], []).append(float(m[2]))
            mean.setdefault(m[1], []).append(float(m[3]))

print(f"\nSUMMARY over {runs} runs (ns per operation)")
print(f"{'scenario':10} {'median-of-medians':>18} {'medians min..max':>18} {'median of means':>16} {'means min..max':>16}")
for k in med:
    print(f"{k:10} {statistics.median(med[k]):18.1f} {min(med[k]):8.1f}..{max(med[k]):<8.1f} "
          f"{statistics.median(mean[k]):16.1f} {min(mean[k]):7.1f}..{max(mean[k]):<7.1f}")
