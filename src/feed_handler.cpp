// ITCH 5.0 feed handler driver and benchmark.
//
//   feed_handler gen  <file> [messages=5000000] [stocks=100] [seed=42]
//       Write a synthetic ITCH 5.0 BinaryFILE (see itch_gen.hpp).
//   feed_handler bench <file> [rate1 rate2 ...]
//       Load the file into memory, then:
//       1. parse_only   : decode + build events, discard        (1 thread)
//       2. inline       : decode + apply to books                (1 thread)
//       3. threaded_max : producer decodes -> SPSC -> consumer applies, flat out
//       4. for each rate (msgs/s): producer paces itself to that rate and
//          stamps each message with the timer just BEFORE decoding it; the
//          consumer stamps right AFTER applying it to the book. The difference
//          (decode + queue hand-off + book update) is recorded per message:
//          exact p50 / p99 / p99.9 and a histogram.
//       Every pass checks that 0 events failed and that the final books agree
//       across passes.
#include "feed.hpp"
#include "itch_gen.hpp"
#include "latency.hpp"
#include "spsc_queue.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace orderbook;
using Clock = std::chrono::steady_clock;
using Queue = SPSCQueue<BookEvent, 4096>;

static std::vector<std::uint8_t> load(const char* path) {
    std::FILE* f = std::fopen(path, "rb");
    if (!f) { std::perror(path); std::exit(1); }
    std::fseek(f, 0, SEEK_END);
    long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<std::uint8_t> v(static_cast<std::size_t>(n));
    if (std::fread(v.data(), 1, v.size(), f) != v.size()) { std::perror("read"); std::exit(1); }
    std::fclose(f);
    return v;
}

static int cmd_gen(int argc, char** argv) {
    itch::GenParams p;
    if (argc > 3) p.messages = std::strtoull(argv[3], nullptr, 10);
    if (argc > 4) p.stocks = static_cast<std::uint16_t>(std::strtoul(argv[4], nullptr, 10));
    if (argc > 5) p.seed = std::strtoull(argv[5], nullptr, 10);
    itch::GenResult g = itch::Generator(p).run();
    std::FILE* f = std::fopen(argv[2], "wb");
    if (!f) { std::perror(argv[2]); return 1; }
    std::fwrite(g.bytes.data(), 1, g.bytes.size(), f);
    std::fclose(f);
    std::printf("GEN file=%s frames=%llu bytes=%zu stocks=%u seed=%llu\n", argv[2],
                static_cast<unsigned long long>(g.frames), g.bytes.size(), p.stocks,
                static_cast<unsigned long long>(p.seed));
    std::printf("GEN mix:");
    for (int t = 0; t < 128; ++t)
        if (g.count_by_type[t]) std::printf(" %c=%llu", t, static_cast<unsigned long long>(g.count_by_type[t]));
    std::printf("\n");
    return 0;
}

// Fingerprint of the final books, to check that every pass ends identical.
static std::uint64_t fingerprint(const BookManager& m) {
    std::uint64_t h = 0;
    for (std::uint32_t loc = 0; loc < 65536; ++loc) {
        const OrderBook* b = m.get(static_cast<std::uint16_t>(loc));
        if (!b) continue;
        h = h * 1000003 + b->order_count();
        h = h * 1000003 + static_cast<std::uint64_t>(b->best_bid_price().value_or(0) * 10000 + 0.5);
        h = h * 1000003 + static_cast<std::uint64_t>(b->best_ask_price().value_or(0) * 10000 + 0.5);
    }
    return h;
}

static double secs(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double>(b - a).count();
}

struct PassResult { double mps; std::uint64_t events; std::uint64_t fp; };

static PassResult pass_parse_only(const std::vector<std::uint8_t>& d) {
    std::uint64_t sink_sum = 0;
    auto sink = [&](const BookEvent& e) { sink_sum += e.ref; };
    EventBuilder<decltype(sink)> eb(sink);
    auto t0 = Clock::now();
    itch::StreamStats st = itch::parse_stream(d.data(), d.size(), eb);
    auto t1 = Clock::now();
    if (sink_sum == 1) std::puts("");
    return {static_cast<double>(st.messages) / secs(t0, t1) / 1e6, eb.events, 0};
}

static PassResult pass_inline(const std::vector<std::uint8_t>& d) {
    auto mgr = std::make_unique<BookManager>();
    auto sink = [&](const BookEvent& e) { mgr->apply(e); };
    EventBuilder<decltype(sink)> eb(sink);
    auto t0 = Clock::now();
    itch::StreamStats st = itch::parse_stream(d.data(), d.size(), eb);
    auto t1 = Clock::now();
    if (mgr->errors()) { std::fprintf(stderr, "inline: %llu errors\n", (unsigned long long)mgr->errors()); std::exit(1); }
    return {static_cast<double>(st.messages) / secs(t0, t1) / 1e6, eb.events, fingerprint(*mgr)};
}

// rate == 0: flat out. Otherwise paced, with per-message latency recorded.
// rec_apply (optional): time of BookManager::apply alone, per message.
static PassResult pass_threaded(const std::vector<std::uint8_t>& d, double rate, LatencyRecorder* rec,
                                LatencyRecorder* rec_apply = nullptr) {
    auto q = std::make_unique<Queue>();
    auto mgr = std::make_unique<BookManager>();
    std::uint64_t frames = 0;
    const double tick_ns = tsc::ns_per_tick();
    const double period_ticks = rate > 0 ? 1e9 / rate / tick_ns : 0;

    std::thread consumer([&] {
        prefer_fast_core();
        for (;;) {
            BookEvent e;
            if (!q->try_pop(e)) continue;
            if (e.type == 0) break;
            if (rec) {
                const std::uint64_t a0 = tsc::now();
                mgr->apply(e);
                const std::uint64_t a1 = tsc::now();
                rec->add(a1 - e.t_enqueue);
                if (rec_apply) rec_apply->add(a1 - a0);
            } else {
                mgr->apply(e);
            }
        }
    });

    auto t0 = Clock::now();
    {
        std::uint64_t stamp = 0;
        auto sink = [&](const BookEvent& e) {
            BookEvent c = e;
            c.t_enqueue = stamp;
            while (!q->try_push(c)) {}
        };
        EventBuilder<decltype(sink)> eb(sink);
        const std::uint64_t start = tsc::now();
        std::size_t off = 0;
        while (off + 2 <= d.size()) {
            const std::size_t len = itch::be16(d.data() + off);
            if (period_ticks > 0) {
                const auto due = start + static_cast<std::uint64_t>(static_cast<double>(frames) * period_ticks);
                while (tsc::now() < due) {}
            }
            stamp = tsc::now();
            itch::parse_message(d.data() + off + 2, len, eb);
            off += 2 + len;
            ++frames;
        }
        BookEvent end{};
        while (!q->try_push(end)) {}
    }
    consumer.join();
    auto t1 = Clock::now();
    if (mgr->errors()) { std::fprintf(stderr, "threaded: %llu errors\n", (unsigned long long)mgr->errors()); std::exit(1); }
    return {static_cast<double>(frames) / secs(t0, t1) / 1e6, mgr->applied(), fingerprint(*mgr)};
}

static int cmd_bench(int argc, char** argv) {
    prefer_fast_core();
    std::vector<std::uint8_t> d = load(argv[2]);
    std::printf("CLOCK source=%s ns_per_tick=%.2f read_cost_ns=%.1f\n", tsc::source_name(),
                tsc::ns_per_tick(), tsc::read_cost_ns());
    std::printf("INPUT file=%s bytes=%zu\n", argv[2], d.size());

    constexpr int kRuns = 5;
    auto report = [](const char* name, std::vector<double> v, std::uint64_t ev) {
        std::sort(v.begin(), v.end());
        std::printf("THROUGHPUT %-14s events=%llu runs=%zu median=%.2f min=%.2f max=%.2f Mmsg/s\n", name,
                    static_cast<unsigned long long>(ev), v.size(), v[v.size() / 2], v.front(), v.back());
    };
    std::vector<double> po, in, th;
    std::uint64_t ev = 0, fp_ref = 0;
    for (int r = 0; r < kRuns; ++r) {
        PassResult a = pass_parse_only(d);
        PassResult b = pass_inline(d);
        PassResult c = pass_threaded(d, 0, nullptr);
        if (r == 0) fp_ref = b.fp;
        if (b.fp != fp_ref || c.fp != fp_ref || c.events != b.events) {
            std::fprintf(stderr, "MISMATCH between passes\n");
            return 1;
        }
        po.push_back(a.mps); in.push_back(b.mps); th.push_back(c.mps);
        ev = b.events;
    }
    report("parse_only", po, ev);
    report("inline", in, ev);
    report("threaded_max", th, ev);

    std::vector<double> rates;
    for (int i = 3; i < argc; ++i) rates.push_back(std::strtod(argv[i], nullptr));
    if (rates.empty()) rates = {1e6, 5e6};
    for (double rate : rates) {
        LatencyRecorder rec(ev), rec_apply(ev);
        PassResult r = pass_threaded(d, rate, &rec, &rec_apply);
        if (r.fp != fp_ref) { std::fprintf(stderr, "MISMATCH paced\n"); return 1; }
        char name[64];
        std::snprintf(name, sizeof name, "tick_to_book@%.1fM/s", rate / 1e6);
        std::printf("PACED target=%.2f achieved=%.2f Mmsg/s\n", rate / 1e6, r.mps);
        rec.print_summary(name);
        rec.print_histogram(name);
        std::snprintf(name, sizeof name, "book_apply@%.1fM/s", rate / 1e6);
        rec_apply.print_summary(name);
    }
    std::printf("CHECKS all passes: 0 failed events, identical final books (fp=%016llx)\n",
                static_cast<unsigned long long>(fp_ref));
    return 0;
}

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "gen") == 0) return cmd_gen(argc, argv);
    if (argc >= 3 && std::strcmp(argv[1], "bench") == 0) return cmd_bench(argc, argv);
    std::fprintf(stderr,
                 "usage: %s gen <file> [messages] [stocks] [seed]\n"
                 "       %s bench <file> [rate_msgs_per_s ...]\n", argv[0], argv[0]);
    return 2;
}
