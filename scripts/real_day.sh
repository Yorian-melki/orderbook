#!/bin/sh
# Real NASDAQ day, streamed: never stores the uncompressed file.
#   scripts/real_day.sh [file.gz] [events_hint]
# Download a prefix first (public sample, ~3.5 GB whole; 500 MB is enough for 40 M messages):
#   curl -L -r 0-524287999 -o data/12302019_first500MB.NASDAQ_ITCH50.gz \
#     "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/12302019.NASDAQ_ITCH50.gz"
# gunzip complains "unexpected end of file" at the truncated end: expected, stderr is dropped.
set -e
F=${1:-data/12302019_first500MB.NASDAQ_ITCH50.gz}
HINT=${2:-39200000}
make -s build/feed_handler
gunzip -c "$F" 2>/dev/null | ./build/feed_handler real - inline
gunzip -c "$F" 2>/dev/null | ./build/feed_handler real - inline-lat "$HINT"
for i in 1 2 3; do gunzip -c "$F" 2>/dev/null | ./build/feed_handler real - paced 1000000 "$HINT"; done
