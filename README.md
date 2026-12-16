# Limit Order Book, Matching Engine & ITCH 5.0 Feed Handler (C++17)

Header-only C++17, standard library only (plus POSIX sockets for the UDP demo).

1. **Order book + matching engine** (single-threaded): price-time priority,
   limit / market / cancel, partial fills, validation, 14 tests including
   200,000 random operations checked against a reference model.
2. **Lock-free SPSC ring buffer** (`src/spsc_queue.hpp`): bounded, acquire/release
   indices on separate 128-byte cache lines, cached copy of the other side's
   index, batch pop (`consume_all`, one release store per batch). 6 tests,
   including two-thread stress runs under ThreadSanitizer.
3. **Market-data feed handler**: decoder for NASDAQ TotalView-ITCH 5.0
   (`src/itch.hpp`), producer thread (decode) -> SPSC queue -> consumer thread
   -> allocation-free flat order books (`src/fast_book.hpp`: pre-faulted pools,
   open-addressing order table, intrusive FIFO per price, integer prices).
   10 tests, including 1,000,000 generated messages whose final books must
   equal the generator's own model and the std:: reference book, level by level.
4. **Per-message latency measurement** (`src/latency.hpp`): hardware counter
   (CNTVCT_EL0 on ARM, RDTSC on x86-64), every sample kept, exact p50 / p99 /
   p99.9 and a log2 histogram. One script reproduces every number below.
5. **UDP multicast replay**: the ITCH file sent as MoldUDP64 packets over
   loopback multicast, received, gap-checked and turned into books.
6. **CI** (GitHub Actions, ubuntu-latest): gcc and clang builds, tests under
   ASan+UBSan and under TSan.

## Architecture

```
 ITCH 5.0 BinaryFILE              (or MoldUDP64 packets on 239.192.0.1, udp_replay)
 [len16][msg][len16][msg]...
            |
            v
 +-------------------------+   48-byte BookEvent    +---------------------------+
 | producer thread         |  ------------------->  | consumer thread           |
 |  itch::parse_stream     |   SPSCQueue<4096>      |  FastBookManager::apply   |
 |  (length-checked,       |   lock-free, no CAS,   |   A/F add, E/C execute,   |
 |   big-endian decode)    |   acquire/release      |   X cancel, D delete,     |
 |  EventBuilder           |                        |   U replace               |
 |  stamp t0 = counter     |   consume_all (batch)  |  stamp t1 = counter       |
 +-------------------------+                        +-------------+-------------+
                                                                  |
                        flat books (src/fast_book.hpp), all memory allocated and touched at start
                        order ref -> open-addressing table -> order pool slot (32 B)
                        order pool slot: shares, level, prev/next (intrusive FIFO, 32-bit indices)
                        per stock and side: sorted array of (price, level), best price at the END
                        (the old std::map / std::list / std::unordered_map book: `bench-std`)

 latency per message = t1 - t0 = decode + queue hand-off + book update
```

## Market-data pipeline: measured numbers

Measured on 2026-12-16 on an **Apple M1 MacBook (8 GB RAM), macOS 14.2.1, on
battery power**, Apple clang 15.0.0, `-std=c++17 -O3 -DNDEBUG`.
Command: `make bench-all` (= `scripts/bench_all.sh`). Raw output, including
every histogram: [`results/latest_2026-12-16.txt`](results/latest_2026-12-16.txt).

**Input is synthetic.** NASDAQ's public sample days are several GB, so
`feed_handler gen` writes a stream with the exact ITCH 5.0 binary layouts and
file framing but random order flow: 5,000,104 messages, 100 stocks, seed 42
(A 1.62 M, F 0.18 M, D 1.69 M, X 0.50 M, U 0.40 M, E 0.30 M, C 0.10 M,
P 0.20 M), at most 1,000 resting orders per stock. It has not been run on a
real NASDAQ day.

**Clock.** CNTVCT_EL0 ticks every 41.67 ns on the M1 (24 MHz), so every
per-message number is a multiple of 41.67 ns and sub-100 ns values are only
accurate to one tick. Reading it costs about 10-14 ns.

Raw output of the before/after comparison below:
[`results/flat_vs_std_2026-12-16.txt`](results/flat_vs_std_2026-12-16.txt).
Every latency figure is the **median over 5 separate runs** (old and new
binaries interleaved), because on a laptop a single run's tail is decided by
whichever OS preemption hit it (the worst run is in the raw file).

| Feed handler, 4.8 M book events | Before: std:: book (commit dae92c6) | After: flat book (cb52c5b) |
|---|---|---|
| Decode only, 1 thread | 260 M msg/s | 258 M msg/s (unchanged) |
| Decode + book, 1 thread | 4.27 M msg/s | 22.7 M msg/s |
| Producer -> SPSC -> consumer, flat out | 4.06 M msg/s | 22.9 M msg/s (best run 26.2) |
| Decode -> queue -> book @ 1 M msg/s: p50 / p90 | 417 ns / 792 ns | 250 ns / 333 ns |
| same: p99 / p99.9 | 131 us / 709 us | 1.8 us / 144 us |
| same, best of 5 runs: p99 / p99.9 / max | 58 us / 290 us / 608 us | 750 ns / 18 us / 84 us |
| Book update alone @ 1 M msg/s: p50 / p99 / p99.9 | 333 ns / 1.0 us / 3.3 us | 167 ns / 375 ns / 625 ns |
| Final books | identical in every pass, 0 unknown-order events; flat == std book | |

Command: `python3 scripts/latency_runs.py 5 ./build/feed_handler bench build/synthetic.itch 1000000`
(`bench-std` instead of `bench` runs the old book in the same binary).

**Where the old 171 us p99 came from.** The std:: book's own service time has
a heavy tail (p99.99 22-44 us, max several ms): one heap allocation per order
and per new level, ~15,000 minor page faults during a single pass while
malloc grows into fresh memory, plus node-based containers that miss cache.
The latency recorder itself added ~4,800 more page faults on the consumer
thread (it only `reserve()`d its buffer). Then queueing amplifies every stall:
the consumer's mean service time was ~400 ns against a message every 1,000 ns,
so after a stall the backlog drains at only ~0.6 messages per us and every
message queued behind the stall inherits it. About 1% of messages sat behind
some stall, which is exactly p99.

**What changed.** (1) Flat book: no allocation, page fault or rehash after
start-up, mean service time ~150 ns (6x headroom at 1 M msg/s instead of 2.5x).
(2) Recorder buffers touched up front. (3) Batch pop on the consumer.
(4) Results reported as medians of several runs, with OS counters printed.
What is left in p99.9 and max is the OS: each paced pass sees 1,900-5,500
involuntary context switches of the process on this laptop. Asking for the
Mach real-time scheduling band (`THREAD_TIME_CONSTRAINT_POLICY`) made it worse
(the kernel demotes a spinning real-time thread: p99 352 us), so it was
removed. Above ~2 M msg/s offered, the instrumented consumer (two counter
reads with `isb` and two recorder writes per message) has too little headroom
and queueing dominates again (median p99 0.65 ms at 2 M, saturated at 5 M).

### SPSC queue alone

| Test | Result |
|---|---|
| Round trip A -> B -> A over two queues, 900,000 timed individually | p50 125 ns, p99 167 ns, p99.9 208 ns, max 23.6 us |
| One way, paced 1 message / 2 us, 900,000 timed | p50 83 ns, p99 125 ns, p99.9 11.2 us |
| Throughput, consumer does ~64 multiply-adds per message | SPSC 19.3 M msg/s vs std::mutex + std::deque 7.2 M msg/s |
| Throughput, consumer does nothing | SPSC 20.4, same SPSC without padding 23.2, mutex + deque 22.0 M msg/s |

What this does and does not show:
- With an idle consumer the queue is almost always empty, so every message
  costs a cross-core cache-line transfer of the producer index, and all three
  queues end up near 20 M msg/s. The lock-free queue pulls ahead (2.7x) once
  the consumer has real work and the mutex is contended.
- **Cache-line padding made no measurable difference on this M1** (padded
  20.4 vs unpadded 23.2 M msg/s idle; 19.3 vs 18.6 with work, within run-to-run
  spread). The padding is kept because it is the standard defence against
  false sharing, but this benchmark does not demonstrate a gain from it.

### UDP multicast replay (loopback)

500,104 messages in 11,936 MoldUDP64 packets (<= 1,400 bytes), sender and
receiver in one process on 127.0.0.1, receiver busy-polls the socket:

| Send rate | Lost packets | wire -> book updated: p50 / p90 / p99 |
|---|---|---|
| 5,000 packets/s (0.21 M msg/s) | 0 | 25 us / 40 us / 3.9 ms |
| 10,000 packets/s (0.42 M msg/s) | 0 | 24 us / 38 us / 9.7 ms |

The minimum is about 8 us and the median about 25 us: this is the macOS
kernel's loopback path, not the handler. Above roughly 25,000 packets/s the
kernel queue grows and latency reaches tens of milliseconds. Gaps are
detected from MoldUDP64 sequence numbers but not recovered (no re-request
server). Linux's `lo` has no multicast by default, so CI builds this tool but
does not run it.

## Order book micro-benchmark


Measured on 2026-12-01: Apple M1 (8 GB RAM), macOS 14.2.1, on AC power,
Apple clang 15.0.0 (clang-1500.3.9.4), `-std=c++17 -O3 -DNDEBUG`.
Command: `make bench5` (5 separate runs of `./build/benchmark`).
Full raw output: [`results/bench5_M1.txt`](results/bench5_M1.txt).

| Scenario (100,000 operations each) | Median ns/op: median of 5 runs | Spread of the 5 run medians | Mean ns/op: median of 5 runs |
|---|---|---|---|
| Add: limit order that does not cross | **82.5** | 82.1 – 82.9 | 88.2 |
| Match: limit order that fully fills exactly one resting order | **130.4** | 119.6 – 149.8 | 187.6 |
| Cancel, random order | **204.0** | 156.2 – 242.7 | 271.8 |
| Cancel, insertion order (cache-friendly comparison) | **60.4** | 57.5 – 62.1 | 73.9 |

How to read it:
- **Batched timing.** On this machine `steady_clock` advances in ticks of
  41.67 ns (timebase 125/3, printed by the benchmark), so timing a single
  ~100 ns operation is only accurate to about one tick. The benchmark reads the
  clock, runs 100 operations, reads it again and divides by 100: 1,000 samples
  of 100 operations per scenario. "Median" is the median of those 1,000
  per-batch averages; "mean" is total time / 100,000.
- **No per-operation P99.** Averaging over 100 operations hides single slow
  operations, so no tail-latency figure is claimed. (Timing operations one by
  one with this clock would still catch slow outliers of several microseconds,
  but only to the nearest 41.67 ns tick; that is not done here.)
- **Warm-up.** Each scenario runs once untimed on a fresh engine, then once timed
  on another fresh engine. Orders are built before the clock starts.
- **Scenario details** (each one checks its own result and aborts if wrong):
  - *Add*: buys at 100..199 and sells at 300..399 alternate, so nothing ever
    crosses; the book grows from 0 to 100,000 orders on 100 levels (50 bid
    levels 100, 102 .. 198 and 50 ask levels 301, 303 .. 399). Check: 0 trades.
  - *Match*: 100,000 resting sells of 10 lots on 100 levels (placed untimed),
    then 100,000 timed buys of 10 lots at 1000. Each buy fills exactly one
    resting order and nothing rests. Timed work includes the `std::vector<Trade>`
    allocation and removing the filled order. Check: 100,000 trades, empty book.
  - *Cancel*: 100,000 resting buys on 100 levels (placed untimed), then all
    cancelled, in a random order (fixed seed) or in insertion order.
    Check: every cancel succeeds, empty book.
- **Cancel is O(1) but slower than add.** Random-order cancels touch 100,000
  orders scattered in memory; insertion-order cancels walk memory in the order
  it was allocated. Same code, two books built the same way, 204.0 vs 60.4 ns.
  The number of steps is the same, so the likely cause is the memory access
  pattern (cache misses); cache misses were not counted with hardware counters.
- **Noise.** Laptop, no core pinning, other applications open. The spread column shows run-to-run variation; the match and
  random-cancel numbers vary most.
- **Scope.** This table is the matching engine alone: no network, no message
  parsing, no threads (see the pipeline section above for those). Each `process_order` call also reads `steady_clock::now()`
  once (17.7–20.6 ns per read in these 5 runs, printed by the benchmark).

## Behaviour

- **Order types**: Limit (match what crosses, the remainder rests on the book),
  Market (match what is available, the remainder is dropped: immediate-or-cancel),
  Cancel by order ID.
- **Price-time priority**: best price first; at equal prices, first in first out.
- **Trade price**: the resting order's price.
- **Partial fills**: the resting order's remainder keeps its place in the queue.
- **Validation, before any matching** (a rejected order never trades and leaves
  the book unchanged; `ExecutionReport.accepted == false` with a reason):
  - `DuplicateId`: an order with the same ID is currently resting in the book.
    IDs of orders that have left the book (filled or cancelled) are not
    remembered and can be reused.
  - `ZeroQuantity`: quantity 0.
  - `InvalidPrice`: limit order whose price is not a finite number > 0.

## Complexity

L = number of price levels on one side, F = number of fills caused by one order.
Hash-table costs are averages (worst case O(n) if many IDs collide).

| Operation | Cost | Why |
|---|---|---|
| Best bid / best ask | O(1) | bids use `std::greater`, so the best price on both sides is `begin()`, which the standard requires to be O(1) |
| Add (non-crossing limit) | O(log L) | find or create the level in `std::map`; list append O(1); hash insert O(1) average, amortised (rehashing) |
| One fill | O(1) average | front of best level; filled order removed through the hash index; emptied level erased by iterator (amortised O(1)) |
| Incoming order | O(F + log L) | F fills, plus O(log L) if a limit remainder rests |
| Cancel | O(1) average | the index stores the level's map iterator and the order's list iterator: no search in the price map |

## Matching engine structure

```
MatchingEngine
  process_order(Order) -> ExecutionReport {accepted, reason, trades, rested_quantity}
  cancel_order(id)     -> bool
  └── OrderBook
        bids_: std::map<double, std::list<Order>, std::greater<double>>   (best = begin())
        asks_: std::map<double, std::list<Order>, std::less<double>>      (best = begin())
        order_locations_: std::unordered_map<id, {side, map iterator, list iterator}>
```

## Design decisions

### `std::map` (in practice a red-black tree) for price levels
Prices stay sorted, the best level is `begin()`, and finding a level is
O(log L) guaranteed. Cost: one heap node per level and pointer chasing, which
is cache-unfriendly. Alternative: a flat array indexed by price tick (O(1)
level access when prices live in a known band).

### `std::list` for the queue at each price
| Structure | Append | Remove front | Remove middle | Iterators of other elements after a removal |
|---|---|---|---|---|
| `std::list` | O(1) | O(1) | O(1) with an iterator | stay valid |
| `std::deque` | O(1) | O(1) | O(n) | invalidated by a middle erase |
| `std::vector` | O(1) amortised | O(n) | O(n) | those after it invalidated |

Of these three, only `std::list` removes an order from the middle of a queue
(a cancel) in O(1) without invalidating the iterators stored in the index.
Fills always take the front of the queue.

### `std::unordered_map` index for cancels
Maps order ID to {side, map iterator of the level, list iterator of the order}.
Without it, a cancel would have to scan the book. With the stored map iterator,
cancel needs no search in the price map either.

**Memory per resting order** (measured with a counting allocator, Apple clang
15 / libc++, arm64): one list node of 56 bytes (`sizeof(Order)` = 40 plus two
pointers) and one hash node of 56 bytes, each rounded to 64 bytes by the
allocator, plus the hash bucket array (8 bytes per bucket). A new price level
adds a 64-byte map node. An order that trades allocates a `std::vector<Trade>`
buffer: 32 bytes for the first fill, then the vector reallocates as it doubles
(64, 128 bytes ...) if the same order has more fills.

## Building and testing

```bash
make test        # 3 test programs, -O3 -DNDEBUG (own CHECK macro, not assert)
make test-asan   # same with -fsanitize=address,undefined
make test-tsan   # SPSC and feed tests with -fsanitize=thread
make bench5      # order book micro-benchmark, 5 runs
make bench-all   # every number in this README -> results/latest_<date>.txt

# or with CMake (what CI runs)
cmake -S . -B build/rel && cmake --build build/rel -j && ctest --test-dir build/rel
cmake -S . -B build/tsan -DSANITIZER=thread -DCMAKE_BUILD_TYPE=Debug   # or =address

./build/feed_handler gen  data.itch 5000000 100 42   # synthetic ITCH 5.0 file
./build/feed_handler bench data.itch 1000000         # flat book: throughput + latency at 1 M msg/s
./build/feed_handler bench-std data.itch 1000000     # same with the std:: book
python3 scripts/latency_runs.py 5 ./build/feed_handler bench data.itch 1000000   # median of 5 runs
./build/udp_replay data.itch 5000                    # multicast replay, 5,000 packets/s
```

Tests: `src/test_spsc.cpp` (6: empty/full/FIFO, 10,000 wrap-arounds,
20 M values across two threads in order, 5 M 64-byte messages with no torn
read, batch pop across threads), `src/test_itch.cpp` (10: hand-written spec bytes for an Add Order, every
encoder round-trips with the spec length, malformed / unknown / truncated
frames, a scripted add-execute-cancel-replace-delete sequence checked queue by
queue, 1 M generated messages vs the generator's model in one thread and
through the queue, generator determinism; flat book: scripted queues, 1 M
generated messages vs model and std book, 200,000 random add / reduce / delete
vs `std::unordered_map` on a deliberately small table). Matching engine tests below.

Tests (`src/tests.cpp`, 14 tests): crossing and non-crossing limit orders,
trade at the resting price, price priority on both sides, FIFO at one price,
partial fill keeping queue position, limit remainder resting, market order
sweeping levels and dropping its remainder, cancel (including an emptied level
and unknown IDs), cancel in the middle of a queue, duplicate-ID rejection
before matching, invalid quantity and price, and 200,000 random operations
compared with a slow reference model (every trade and the order count after
each operation; every queue of every level every 1,000 operations).

## Limitations

- Feed handler: benchmarked on a synthetic ITCH stream only, never on a real
  NASDAQ day. Lost UDP packets are detected, not recovered. No snapshot /
  recovery, no handling of trading halts or crosses beyond skipping them.
- Latency numbers come from a laptop (macOS, no core pinning or isolation,
  other applications running, on battery), with a 41.67 ns clock tick.
- Matching-engine book (not the feed book): prices are `double`: two prices that differ only by rounding error would be
  two different levels. A production book stores integer ticks.
- Duplicate detection only covers IDs currently resting in the book.
- No order modify (cancel and resend loses priority), no self-trade prevention,
  no iceberg orders.
- The matching engine is single-threaded (the feed pipeline uses one thread
  per stage, but each book is touched by one thread only). `process_order` allocates a `std::vector<Trade>` when an
  order trades and reads the clock once per order.
- Matching-engine book: heap allocation per order (list node, hash node). The
  feed handler's flat book (`fast_book.hpp`) removes it; the matching engine
  has not been ported to it yet.
- Flat book: capacity fixed at start (live orders; sized from a pre-scan in
  the benchmark, from past peaks in production). Its footprint is 64 B per
  order of capacity and decides cache residency: 2^20 gives 16.6 M msg/s
  inline on the M1, 2^18 gives 25 M msg/s. A level far from the best price
  costs a longer scan of the side array (the synthetic flow stays within
  50 ticks of mid).

## File structure

```
quant-orderbook/
├── src/
│   ├── order.hpp            # Order struct
│   ├── order_book.hpp       # Price levels, queues, cancel index, reduce/find
│   ├── matching_engine.hpp  # Validation and matching
│   ├── spsc_queue.hpp       # Lock-free single-producer/single-consumer ring
│   ├── latency.hpp          # Cycle counter + exact percentiles + histogram
│   ├── itch.hpp             # ITCH 5.0 decoder / encoder, BinaryFILE framing
│   ├── itch_gen.hpp         # Deterministic synthetic ITCH stream + model
│   ├── feed.hpp             # ITCH -> BookEvent -> per-stock books (std:: book)
│   ├── fast_book.hpp        # Allocation-free flat book used by the feed handler
│   ├── feed_handler.cpp     # gen / bench driver (threads, pacing, latency)
│   ├── udp_replay.cpp       # MoldUDP64 multicast replay over loopback
│   ├── tests.cpp            # Matching engine tests + reference model
│   ├── test_spsc.cpp        # SPSC tests
│   ├── test_itch.cpp        # Decoder and feed handler tests
│   ├── benchmark.cpp        # Order book micro-benchmark (batched)
│   └── bench_spsc.cpp       # Queue throughput and latency
├── scripts/bench5.py        # Order book benchmark x5
├── scripts/bench_all.sh     # Every README number, with machine info
├── scripts/latency_runs.py  # Median / worst of N runs of a latency bench
├── results/                 # Raw benchmark outputs
├── .github/workflows/ci.yml # gcc, clang, ASan+UBSan, TSan
├── CMakeLists.txt
├── Makefile
└── README.md
```

## Credits

Design ideas taken from published work; all code in this repository was
written for it (nothing copied):

- Flat book layout (pre-allocated order and level pools, sorted level array
  with the best price at the end, integer prices): the "optimized" market
  manager of **CppTrader** by Ivan Shynkarenka
  (https://github.com/chronoxor/CppTrader, MIT licence), and WK Selph,
  "How to Build a Fast Limit Order Book" (2011).
- SPSC queue with cached copies of the other side's index: Erik Rigtorp's
  **SPSCQueue** (https://github.com/rigtorp/SPSCQueue, MIT licence) and the
  folly ProducerConsumerQueue.
- Measuring latency with an open-loop (fixed-schedule) producer so queueing
  delay is not hidden ("coordinated omission"): Gil Tene's talks and
  HdrHistogram.
