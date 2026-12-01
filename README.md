# Limit Order Book & Matching Engine (C++17)

A single-threaded limit order book and matching engine in C++17, header-only,
standard library only. Price-time priority, limit / market / cancel, partial
fills, input validation, unit tests and a randomised check against a reference
model, and a batched latency benchmark.

## Performance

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
- **Scope.** Matching logic only: no network, no message parsing, no
  multi-threading. Each `process_order` call also reads `steady_clock::now()`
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

## Architecture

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
make test        # unit tests, -O3 -DNDEBUG (tests use their own CHECK macro, not assert)
make test-asan   # same tests with -fsanitize=address,undefined
make bench       # one benchmark run
make bench5      # 5 runs + median-of-medians and spread
```

Tests (`src/tests.cpp`, 14 tests): crossing and non-crossing limit orders,
trade at the resting price, price priority on both sides, FIFO at one price,
partial fill keeping queue position, limit remainder resting, market order
sweeping levels and dropping its remainder, cancel (including an emptied level
and unknown IDs), cancel in the middle of a queue, duplicate-ID rejection
before matching, invalid quantity and price, and 200,000 random operations
compared with a slow reference model (every trade and the order count after
each operation; every queue of every level every 1,000 operations).

## Limitations

- Prices are `double`: two prices that differ only by rounding error would be
  two different levels. A production book stores integer ticks.
- Duplicate detection only covers IDs currently resting in the book.
- No order modify (cancel and resend loses priority), no self-trade prevention,
  no iceberg orders.
- Single-threaded. `process_order` allocates a `std::vector<Trade>` when an
  order trades and reads the clock once per order.
- Heap allocation per order (list node, hash node). A memory pool and intrusive
  lists would remove it.

## File structure

```
quant-orderbook/
├── src/
│   ├── order.hpp            # Order struct
│   ├── order_book.hpp       # Price levels, queues, cancel index
│   ├── matching_engine.hpp  # Validation and matching
│   ├── tests.cpp            # Unit tests + randomised reference check
│   └── benchmark.cpp        # Batched latency benchmark
├── scripts/bench5.py        # Runs the benchmark 5 times and summarises
├── results/bench5_M1.txt    # Raw output behind the Performance table
├── Makefile
├── README.md
└── SOT.md                   # Project tracking
```
