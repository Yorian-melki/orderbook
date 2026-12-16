// SPSC queue benchmark.
//   1. Throughput: one producer pushes N uint64 values as fast as it can, one
//      consumer pops them. Three queues compared:
//        spsc_padded   : SPSCQueue, indices on separate 128-byte lines
//        spsc_unpadded : same code, alignment 8 -> indices share a cache line
//        mutex_deque   : std::mutex + std::deque baseline
//   2. Round-trip latency (ping-pong over two padded queues): thread A pushes a
//      timestamp, thread B pops it and pushes it back, A records now - t0.
//      Every round trip is timed individually (no batching).
//   3. One-way latency: producer stamps each message with the timer just before
//      try_push, consumer reads the timer right after try_pop. Messages are
//      paced (~1 every 2 us) so the queue is almost always empty: this measures
//      the hand-off between cores, not queueing delay.
// Threads are not pinned: macOS offers no core-affinity API on Apple Silicon.
#include "latency.hpp"
#include "spsc_queue.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>

using namespace orderbook;
using Clock = std::chrono::steady_clock;

static constexpr std::uint64_t kThroughputN = 50'000'000;
static constexpr std::size_t kCap = 4096;
static volatile std::uint64_t sink_ = 0;

// work_per_msg > 0 makes the consumer do a little arithmetic per message
// (a stand-in for applying it to a book), so the queue stays non-empty and
// both threads write their index on every message.
template <typename Q>
static double run_throughput(std::uint64_t n, int work_per_msg = 0) {
    auto q = std::make_unique<Q>();
    std::atomic<bool> go{false};
    std::thread prod([&] {
        prefer_fast_core();
        while (!go.load(std::memory_order_acquire)) {}
        for (std::uint64_t i = 0; i < n; ++i)
            while (!q->try_push(i)) {}
    });
    std::uint64_t sum = 0;
    auto t0 = Clock::now();
    go.store(true, std::memory_order_release);
    for (std::uint64_t i = 0; i < n;) {
        std::uint64_t v;
        if (q->try_pop(v)) {
            std::uint64_t x = v;
            for (int w = 0; w < work_per_msg; ++w) x = x * 6364136223846793005ULL + 1442695040888963407ULL;
            sink_ += x;
            sum += v;
            ++i;
        }
    }
    auto t1 = Clock::now();
    prod.join();
    if (sum != n * (n - 1) / 2) { std::fprintf(stderr, "checksum mismatch\n"); std::exit(1); }
    double s = std::chrono::duration<double>(t1 - t0).count();
    return static_cast<double>(n) / s / 1e6;  // million msgs / s
}

struct MutexDeque {
    std::mutex m;
    std::deque<std::uint64_t> d;
    bool try_push(std::uint64_t v) {
        std::lock_guard<std::mutex> g(m);
        if (d.size() >= kCap) return false;
        d.push_back(v);
        return true;
    }
    bool try_pop(std::uint64_t& v) {
        std::lock_guard<std::mutex> g(m);
        if (d.empty()) return false;
        v = d.front();
        d.pop_front();
        return true;
    }
};

static void throughput_suite() {
    using Padded = SPSCQueue<std::uint64_t, kCap>;
    using Unpadded = SPSCQueue<std::uint64_t, kCap, 8>;
    constexpr int kRuns = 5;
    double p[kRuns], u[kRuns], m[kRuns], pw[kRuns], uw[kRuns], mw[kRuns];
    for (int r = 0; r < kRuns; ++r) {
        p[r] = run_throughput<Padded>(kThroughputN);
        u[r] = run_throughput<Unpadded>(kThroughputN);
        m[r] = run_throughput<MutexDeque>(kThroughputN / 10);
        pw[r] = run_throughput<Padded>(kThroughputN / 5, 64);
        uw[r] = run_throughput<Unpadded>(kThroughputN / 5, 64);
        mw[r] = run_throughput<MutexDeque>(kThroughputN / 10, 64);
    }
    auto report = [&](const char* name, double* v, std::uint64_t n) {
        std::sort(v, v + kRuns);
        std::printf("THROUGHPUT %-18s msgs_per_run=%llu runs=%d median=%.1f min=%.1f max=%.1f Mmsg/s\n",
                    name, static_cast<unsigned long long>(n), kRuns, v[kRuns / 2], v[0], v[kRuns - 1]);
    };
    report("spsc_padded", p, kThroughputN);
    report("spsc_unpadded", u, kThroughputN);
    report("mutex_deque", m, kThroughputN / 10);
    report("spsc_padded+work", pw, kThroughputN / 5);
    report("spsc_unpadded+work", uw, kThroughputN / 5);
    report("mutex_deque+work", mw, kThroughputN / 10);
}

static void round_trip_suite(std::uint64_t n) {
    auto ping = std::make_unique<SPSCQueue<std::uint64_t, 1024>>();
    auto pong = std::make_unique<SPSCQueue<std::uint64_t, 1024>>();
    std::thread echo([&] {
        prefer_fast_core();
        for (std::uint64_t i = 0; i < n; ++i) {
            std::uint64_t v;
            while (!ping->try_pop(v)) {}
            while (!pong->try_push(v)) {}
        }
    });
    LatencyRecorder rec(n);
    for (std::uint64_t i = 0; i < n; ++i) {
        std::uint64_t t0 = tsc::now();
        while (!ping->try_push(t0)) {}
        std::uint64_t back;
        while (!pong->try_pop(back)) {}
        std::uint64_t t1 = tsc::now();
        if (i >= n / 10) rec.add(t1 - back);  // first 10% = warm-up
    }
    echo.join();
    rec.print_summary("spsc_round_trip");
    rec.print_histogram("spsc_round_trip");
}

static void one_way_suite(std::uint64_t n) {
    auto q = std::make_unique<SPSCQueue<std::uint64_t, 1024>>();
    LatencyRecorder rec(n);
    std::thread cons([&] {
        prefer_fast_core();
        for (std::uint64_t i = 0; i < n; ++i) {
            std::uint64_t t0;
            while (!q->try_pop(t0)) {}
            std::uint64_t t1 = tsc::now();
            if (i >= n / 10) rec.add(t1 - t0);
        }
    });
    const auto pace = static_cast<std::uint64_t>(2000.0 / tsc::ns_per_tick());
    for (std::uint64_t i = 0; i < n; ++i) {
        std::uint64_t start = tsc::now();
        while (tsc::now() - start < pace) {}
        while (!q->try_push(tsc::now())) {}
    }
    cons.join();
    rec.print_summary("spsc_one_way_paced");
    rec.print_histogram("spsc_one_way_paced");
}

int main() {
    prefer_fast_core();
    std::printf("CLOCK source=%s ns_per_tick=%.2f read_cost_ns=%.1f\n", tsc::source_name(),
                tsc::ns_per_tick(), tsc::read_cost_ns());
    throughput_suite();
    round_trip_suite(1'000'000);
    one_way_suite(1'000'000);
    return 0;
}
