#ifndef LATENCY_HPP
#define LATENCY_HPP

// Cheap timestamp counter + exact-percentile latency recorder.
//
// Clock source, chosen at compile time:
//   aarch64 : CNTVCT_EL0, the ARM generic timer (user-readable). On Apple M1
//             it runs at 24 MHz, i.e. one tick = 41.67 ns. That is the
//             resolution of every per-event number measured with it.
//   x86-64  : RDTSC (invariant TSC on modern CPUs), calibrated once against
//             std::chrono::steady_clock.
//   other   : std::chrono::steady_clock.
// Ticks are converted to nanoseconds only when results are reported.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif
#if defined(__APPLE__)
#include <pthread/qos.h>
#endif

namespace orderbook {

namespace tsc {

inline std::uint64_t now() noexcept {
#if defined(__aarch64__)
    std::uint64_t v;  // note: ";" starts a comment in Apple's assembler, so use "\n\t"
    asm volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(v) : : "memory");
    return v;
#elif defined(__x86_64__) || defined(_M_X64)
    return __rdtsc();
#else
    return static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

inline const char* source_name() {
#if defined(__aarch64__)
    return "cntvct_el0";
#elif defined(__x86_64__) || defined(_M_X64)
    return "rdtsc";
#else
    return "steady_clock";
#endif
}

// Nanoseconds per tick.
inline double ns_per_tick() {
    static const double v = [] {
#if defined(__aarch64__)
        std::uint64_t freq;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        return 1e9 / static_cast<double>(freq);
#elif defined(__x86_64__) || defined(_M_X64)
        using clk = std::chrono::steady_clock;
        auto t0 = clk::now();
        std::uint64_t c0 = __rdtsc();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        auto t1 = clk::now();
        std::uint64_t c1 = __rdtsc();
        double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
        return ns / static_cast<double>(c1 - c0);
#else
        using P = std::chrono::steady_clock::period;
        return 1e9 * static_cast<double>(P::num) / static_cast<double>(P::den);
#endif
    }();
    return v;
}

// Median cost of one now() call, in ns (back-to-back reads, batched).
inline double read_cost_ns() {
    constexpr int kBatch = 1000;
    std::vector<double> s;
    for (int r = 0; r < 101; ++r) {
        std::uint64_t t0 = now(), sink = 0;
        for (int i = 0; i < kBatch; ++i) sink += now();
        std::uint64_t t1 = now();
        if (sink == 42) std::puts("");  // keep the loop
        s.push_back(static_cast<double>(t1 - t0) * ns_per_tick() / kBatch);
    }
    std::nth_element(s.begin(), s.begin() + 50, s.end());
    return s[50];
}

} // namespace tsc

// Ask the OS to run the calling thread on a fast core. macOS has no way to pin
// a thread to a core on Apple Silicon; the highest QoS class makes the
// scheduler prefer performance cores (a hint, not a guarantee). No-op elsewhere
// (on Linux, use taskset / isolcpus outside the program).
inline void prefer_fast_core() {
#if defined(__APPLE__)
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
}


// Stores every sample (ticks) and reports exact order statistics.
// The constructor allocates AND touches `reserve` slots (resize, not reserve):
// with a plain reserve() the first write to each fresh page takes a page fault
// on the recording thread, i.e. the measurement itself would add tail latency.
class LatencyRecorder {
public:
    explicit LatencyRecorder(std::size_t reserve = 0) : samples_(reserve) {}

    void add(std::uint64_t ticks) {
        if (n_ < samples_.size()) samples_[n_] = ticks;
        else samples_.push_back(ticks);
        ++n_;
        sorted_ = false;
    }
    std::size_t count() const { return n_; }
    void clear() { n_ = 0; sorted_ = false; }

    struct Summary {
        std::size_t n = 0;
        double min_ns = 0, p50_ns = 0, p90_ns = 0, p99_ns = 0, p999_ns = 0,
               p9999_ns = 0, max_ns = 0, mean_ns = 0;
    };

    Summary summarize() {
        Summary s;
        trim();
        s.n = samples_.size();
        if (s.n == 0) return s;
        sort();
        const double k = tsc::ns_per_tick();
        auto q = [&](double p) {
            // nearest-rank percentile
            std::size_t idx = static_cast<std::size_t>(p * static_cast<double>(s.n - 1) + 0.5);
            return static_cast<double>(samples_[idx]) * k;
        };
        double sum = 0;
        for (auto v : samples_) sum += static_cast<double>(v);
        s.min_ns = static_cast<double>(samples_.front()) * k;
        s.max_ns = static_cast<double>(samples_.back()) * k;
        s.mean_ns = sum / static_cast<double>(s.n) * k;
        s.p50_ns = q(0.50);
        s.p90_ns = q(0.90);
        s.p99_ns = q(0.99);
        s.p999_ns = q(0.999);
        s.p9999_ns = q(0.9999);
        return s;
    }

    // One machine-readable line, parsed by scripts/bench_latency.py.
    void print_summary(const char* name) {
        Summary s = summarize();
        std::printf("LATENCY %-22s n=%zu min=%.1f p50=%.1f p90=%.1f p99=%.1f "
                    "p99.9=%.1f p99.99=%.1f max=%.1f mean=%.1f ns\n",
                    name, s.n, s.min_ns, s.p50_ns, s.p90_ns, s.p99_ns, s.p999_ns,
                    s.p9999_ns, s.max_ns, s.mean_ns);
    }

    // ASCII histogram with log2-spaced buckets (in ns).
    void print_histogram(const char* name, int width = 50) {
        trim();
        if (samples_.empty()) return;
        sort();
        const double k = tsc::ns_per_tick();
        std::vector<std::pair<double, std::size_t>> buckets;  // upper bound, count
        double ub = 32;
        std::size_t i = 0;
        while (i < samples_.size()) {
            std::size_t c = 0;
            while (i < samples_.size() && static_cast<double>(samples_[i]) * k < ub) { ++c; ++i; }
            buckets.emplace_back(ub, c);
            ub *= 2;
        }
        std::size_t mx = 0;
        for (auto& b : buckets) mx = std::max(mx, b.second);
        std::printf("HISTOGRAM %s (ns, log2 buckets)\n", name);
        double lo = 0;
        for (auto& b : buckets) {
            int bar = mx ? static_cast<int>(static_cast<double>(b.second) * width / static_cast<double>(mx)) : 0;
            if (b.second && bar == 0) bar = 1;
            std::printf("  [%8.0f, %8.0f) %10zu %6.2f%% %s\n", lo, b.first, b.second,
                        100.0 * static_cast<double>(b.second) / static_cast<double>(samples_.size()),
                        std::string(static_cast<std::size_t>(bar), '#').c_str());
            lo = b.first;
        }
    }

private:
    std::vector<std::uint64_t> samples_;
    std::size_t n_ = 0;
    bool sorted_ = false;
    void trim() { if (samples_.size() != n_) samples_.resize(n_); }
    void sort() {
        if (!sorted_) { std::sort(samples_.begin(), samples_.end()); sorted_ = true; }
    }
};

} // namespace orderbook

#endif // LATENCY_HPP
