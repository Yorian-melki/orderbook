#!/usr/bin/env bash
# Reproduce every number in the README Performance section.
# Usage: ./scripts/bench_all.sh   (or: make bench-all)
# Writes results/latest_<YYYY-MM-DD>.txt. Deletes the generated ITCH files
# (about 170 MB) at the end.
set -euo pipefail
cd "$(dirname "$0")/.."
make -s all
out="results/latest_$(date +%F).txt"
itch="build/synthetic.itch"
{
  echo "date: $(date '+%F %H:%M %Z')"
  echo "commit: $(git rev-parse --short HEAD)$(git diff --quiet || echo ' + uncommitted changes')"
  if [ "$(uname)" = "Darwin" ]; then
    echo "machine: $(sysctl -n machdep.cpu.brand_string), $(( $(sysctl -n hw.memsize) / 1073741824 )) GB, macOS $(sw_vers -productVersion), cache line $(sysctl -n hw.cachelinesize) B"
    echo "power: $(pmset -g batt | head -1)"
  else
    echo "machine: $(lscpu | sed -n 's/^Model name: *//p'), $(uname -sr)"
  fi
  echo "compiler: $(${CXX:-clang++} --version | head -1)"
  echo "build: -std=c++17 -O3 -DNDEBUG (see Makefile)"
  echo
  echo "### order book micro-benchmark (5 runs)"
  python3 scripts/bench5.py ./build/benchmark 5 | sed -n '/SUMMARY/,$p'
  echo
  echo "### SPSC queue"
  ./build/bench_spsc
  echo
  echo "### ITCH feed handler (synthetic stream: 5,000,000 messages, 100 stocks, seed 42)"
  ./build/feed_handler gen "$itch" 5000000 100 42
  echo "# one full run of each book (histograms)"
  ./build/feed_handler bench "$itch" 1000000 2000000
  ./build/feed_handler bench-std "$itch" 1000000
  echo "# median / worst of 5 runs (what the README quotes)"
  python3 scripts/latency_runs.py 5 ./build/feed_handler bench "$itch" 1000000
  python3 scripts/latency_runs.py 5 ./build/feed_handler bench-std "$itch" 1000000
  echo
  echo "### UDP multicast replay over loopback (500,000 messages)"
  ./build/feed_handler gen build/small.itch 500000 100 42
  ./build/udp_replay build/small.itch 5000
  ./build/udp_replay build/small.itch 10000
} 2>&1 | tee "$out"
rm -f "$itch" build/small.itch
echo "wrote $out"
