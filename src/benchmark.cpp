// Latency benchmark: three separate scenarios, each timed in batches.
//
// Why batches: on Apple Silicon, steady_clock advances in ticks of 41.67 ns
// (24 MHz), so timing ONE ~100 ns operation is accurate to +/- one tick.
// Instead we read the clock, run BATCH = 100 operations, read the clock again
// and divide by 100. One batch lasts several microseconds, so one clock tick
// is below 1% of it. Each scenario gives 1,000 batch samples (100,000 ops).
// Reported: median of the 1,000 per-batch averages, and the overall mean
// (total time / 100,000). Batching hides the cost of single slow operations,
// so this benchmark does NOT report a per-operation P99.
//
// Each scenario runs once untimed (warm-up) on a fresh engine, then once
// timed on another fresh engine. Order objects are built before timing.
#include "matching_engine.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <random>
#include <vector>
#if defined(__APPLE__)
#include <mach/mach_time.h>
#endif

using namespace orderbook;
using Clock = std::chrono::steady_clock;

constexpr int N = 100000;   // measured operations per scenario
constexpr int BATCH = 100;  // operations per timed sample
static volatile uint64_t g_sink = 0;

static void require(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "BENCHMARK SELF-CHECK FAILED: %s\n", what); std::exit(1); }
}

static Order make_limit(uint64_t id, Side side, double price, uint32_t qty) {
    Order o{};
    o.id = id; o.type = OrderType::Limit; o.side = side; o.price = price; o.quantity = qty;
    return o;
}

// Runs op(i) for i in [0, N), timing each block of BATCH calls.
// Returns the per-operation time (ns) of each batch.
template <typename Op>
static std::vector<double> run_batched(Op&& op) {
    std::vector<double> samples;
    samples.reserve(N / BATCH);
    for (int b = 0; b < N; b += BATCH) {
        auto t0 = Clock::now();
        for (int i = b; i < b + BATCH; ++i) op(i);
        auto t1 = Clock::now();
        double ns = (double)std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        samples.push_back(ns / BATCH);
    }
    return samples;
}

// Scenario 1: PURE ADD. Buys at 100..199, sells at 300..399: they never cross,
// so every operation only places an order (book grows from 0 to 100,000
// orders over 100 price levels: buys use even i, so bids sit on 100, 102 ..
// 198; sells use odd i, so asks sit on 301, 303 .. 399). Self-check: 0 trades.
static std::vector<double> scenario_add() {
    std::vector<Order> orders(N);
    for (int i = 0; i < N; ++i) {
        bool buy = (i % 2 == 0);
        orders[i] = make_limit(i, buy ? Side::Buy : Side::Sell,
                               buy ? 100.0 + (i % 100) : 300.0 + (i % 100), 10);
    }
    MatchingEngine e;
    uint64_t trades = 0;
    auto s = run_batched([&](int i) { trades += e.process_order(orders[i]).trades.size(); });
    require(trades == 0, "add scenario produced trades");
    require(e.book().order_count() == (size_t)N, "add scenario: not all orders rest");
    g_sink += trades;
    return s;
}

// Scenario 2: PURE MATCH. Untimed: place 100,000 sells (10 lots, 100 levels
// 300..399). Timed: 100,000 buys of 10 lots at 1000. Each buy fully fills
// exactly one resting sell (best price, then FIFO), and nothing rests.
// Timed work per op: validation, 1 trade, removal of the filled order, level
// erase when a level empties, and the std::vector<Trade> allocation.
// Self-check: exactly 100,000 trades and an empty book at the end.
static std::vector<double> scenario_match() {
    MatchingEngine e;
    for (int i = 0; i < N; ++i) {
        e.process_order(make_limit(i, Side::Sell, 300.0 + (i % 100), 10));
    }
    std::vector<Order> buys(N);
    for (int i = 0; i < N; ++i) buys[i] = make_limit(N + i, Side::Buy, 1000.0, 10);
    uint64_t trades = 0;
    auto s = run_batched([&](int i) { trades += e.process_order(buys[i]).trades.size(); });
    require(trades == (uint64_t)N, "match scenario: expected exactly one trade per op");
    require(e.book().order_count() == 0, "match scenario: book not empty");
    g_sink += trades;
    return s;
}

// Scenario 3: CANCEL. Untimed: place 100,000 buys over 100 levels (100..199).
// Timed: cancel all of them. random_order = true: random order (fixed seed),
// so cancels hit the middle of queues and scattered memory. false: insertion
// order (ID 0, 1, 2, ...), the cache-friendly best case, shown for comparison.
// Self-check: all succeed, book empty.
static std::vector<double> scenario_cancel(bool random_order) {
    MatchingEngine e;
    for (int i = 0; i < N; ++i) {
        e.process_order(make_limit(i, Side::Buy, 100.0 + (i % 100), 10));
    }
    std::vector<uint64_t> ids(N);
    std::iota(ids.begin(), ids.end(), 0);
    if (random_order) std::shuffle(ids.begin(), ids.end(), std::mt19937_64(42));
    uint64_t ok = 0;
    auto s = run_batched([&](int i) { ok += e.cancel_order(ids[i]); });
    require(ok == (uint64_t)N, "cancel scenario: a cancel failed");
    require(e.book().order_count() == 0, "cancel scenario: book not empty");
    g_sink += ok;
    return s;
}

static void report(const char* name, std::vector<double> s) {
    double mean = std::accumulate(s.begin(), s.end(), 0.0) / s.size();
    std::sort(s.begin(), s.end());
    double median = (s[s.size() / 2 - 1] + s[s.size() / 2]) / 2.0; // even count
    std::printf("RESULT %-10s median_ns_per_op=%.1f mean_ns_per_op=%.1f samples=%zu batch=%d ops=%d\n",
                name, median, mean, s.size(), BATCH, N);
}

static void clock_info() {
    // Smallest non-zero step seen between two consecutive clock reads,
    // and the cost of one clock read.
    long long min_step = -1;
    auto prev = Clock::now();
    const int READS = 1000000;
    auto t0 = Clock::now();
    for (int i = 0; i < READS; ++i) {
        auto now = Clock::now();
        long long d = std::chrono::duration_cast<std::chrono::nanoseconds>(now - prev).count();
        if (d > 0 && (min_step < 0 || d < min_step)) min_step = d;
        prev = now;
    }
    auto t1 = Clock::now();
    double read_cost = (double)std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count() / READS;
#if defined(__APPLE__)
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    std::printf("CLOCK timebase=%u/%u ns_per_tick=%.2f min_nonzero_step_ns=%lld read_cost_ns=%.1f\n",
                tb.numer, tb.denom, (double)tb.numer / tb.denom, min_step, read_cost);
#else
    std::printf("CLOCK min_nonzero_step_ns=%lld read_cost_ns=%.1f\n", min_step, read_cost);
#endif
}

int main() {
    clock_info();
    // Warm-up: one full untimed pass of each scenario.
    scenario_add();
    scenario_match();
    scenario_cancel(true);
    scenario_cancel(false);
    // Measured pass.
    report("add", scenario_add());
    report("match", scenario_match());
    report("cancel", scenario_cancel(true));
    report("cancel_seq", scenario_cancel(false));
    std::printf("CHECKS add:0_trades,100000_resting match:100000_trades,book_empty cancel:100000_ok,book_empty cancel_seq:100000_ok,book_empty sink=%llu\n",
                (unsigned long long)g_sink);
    return 0;
}
