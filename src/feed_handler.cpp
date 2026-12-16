// ITCH 5.0 feed handler driver and benchmark.
//
//   feed_handler gen  <file> [messages=5000000] [stocks=100] [seed=42]
//       Write a synthetic ITCH 5.0 BinaryFILE (see itch_gen.hpp).
//   feed_handler real <file|-> inline|inline-lat|paced <rate> ...  (see cmd_real)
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
#include "fast_book.hpp"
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
#include <type_traits>
#include <vector>
#include <sys/resource.h>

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

// Fingerprint of the final books, to check that every pass (and both book
// implementations) end identical. Prices as integers (1/10000 $).
static std::uint64_t fingerprint(const BookManager& m) {
    std::uint64_t h = 0;
    for (std::uint32_t loc = 0; loc < 65536; ++loc) {
        const OrderBook* b = m.get(static_cast<std::uint16_t>(loc));
        if (!b || b->order_count() == 0) continue;
        h = h * 1000003 + b->order_count();
        h = h * 1000003 + static_cast<std::uint64_t>(b->best_bid_price().value_or(0) * 10000 + 0.5);
        h = h * 1000003 + static_cast<std::uint64_t>(b->best_ask_price().value_or(0) * 10000 + 0.5);
    }
    return h;
}
static std::uint64_t fingerprint(const FastBookManager& m) {
    std::uint64_t h = 0;
    for (std::uint32_t loc = 0; loc < 65536; ++loc) {
        const auto l = static_cast<std::uint16_t>(loc);
        if (m.order_count(l) == 0) continue;
        h = h * 1000003 + m.order_count(l);
        h = h * 1000003 + m.best_bid(l);
        h = h * 1000003 + m.best_ask(l);
    }
    return h;
}

// Process-wide OS counters (macOS has no per-thread getrusage).
struct OsCounters {
    long minflt, majflt, nivcsw;
    static OsCounters now() {
        rusage r{};
        getrusage(RUSAGE_SELF, &r);
        return {r.ru_minflt, r.ru_majflt, r.ru_nivcsw};
    }
};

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

// Capacity of the flat book (live orders). Set by cmd_bench from a pre-scan:
// next power of two >= 2x the peak number of live orders in the file, the
// same way a production handler is sized from previous days' peaks.
static std::uint32_t g_flat_capacity = 1u << 20;
template <typename Mgr> static std::unique_ptr<Mgr> make_mgr() { return std::make_unique<Mgr>(); }
template <> std::unique_ptr<FastBookManager> make_mgr<FastBookManager>() {
    return std::make_unique<FastBookManager>(g_flat_capacity);
}

template <typename Mgr>
static PassResult pass_inline(const std::vector<std::uint8_t>& d) {
    auto mgr = make_mgr<Mgr>();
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
template <typename Mgr>
static PassResult pass_threaded(const std::vector<std::uint8_t>& d, double rate, LatencyRecorder* rec,
                                LatencyRecorder* rec_apply = nullptr) {
    auto q = std::make_unique<Queue>();
    auto mgr = make_mgr<Mgr>();
    std::uint64_t frames = 0;
    const double tick_ns = tsc::ns_per_tick();
    const double period_ticks = rate > 0 ? 1e9 / rate / tick_ns : 0;

    std::thread consumer([&] {
        prefer_fast_core();
        bool done = false;
        auto handle = [&](const BookEvent& e) {
            if (e.type == 0) { done = true; return; }
            if (rec) {
                const std::uint64_t a0 = tsc::now();
                mgr->apply(e);
                const std::uint64_t a1 = tsc::now();
                rec->add(a1 - e.t_enqueue);
                if (rec_apply) rec_apply->add(a1 - a0);
            } else {
                mgr->apply(e);
            }
        };
        while (!done) q->consume_all(handle);  // batch pop: one head store per batch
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

template <typename Mgr>
static int cmd_bench(int argc, char** argv, const char* book_name) {
    prefer_fast_core();
    std::vector<std::uint8_t> d = load(argv[2]);
    std::printf("CLOCK source=%s ns_per_tick=%.2f read_cost_ns=%.1f\n", tsc::source_name(),
                tsc::ns_per_tick(), tsc::read_cost_ns());
    {   // pre-scan: peak live orders -> flat book capacity
        FastBookManager probe(1u << 21, 1u << 18);  // 128 MB, freed after the scan
        auto sink = [&](const BookEvent& e) { probe.apply(e); };
        EventBuilder<decltype(sink)> eb(sink);
        itch::parse_stream(d.data(), d.size(), eb);
        if (probe.errors()) { std::fprintf(stderr, "pre-scan: more than 2M live orders\n"); return 1; }
        std::uint32_t cap = 1;
        while (cap < 2 * probe.peak_orders()) cap <<= 1;
        g_flat_capacity = cap;
        std::printf("INPUT file=%s bytes=%zu book=%s peak_live_orders=%zu flat_capacity=%u\n", argv[2],
                    d.size(), book_name, probe.peak_orders(), cap);
    }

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
        PassResult b = pass_inline<Mgr>(d);
        PassResult c = pass_threaded<Mgr>(d, 0, nullptr);
        if (r == 0) {
            fp_ref = b.fp;
            // Cross-check against the other book implementation, once.
            using Other = std::conditional_t<std::is_same_v<Mgr, BookManager>, FastBookManager, BookManager>;
            if (pass_inline<Other>(d).fp != fp_ref) { std::fprintf(stderr, "MISMATCH std vs flat book\n"); return 1; }
        }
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
        LatencyRecorder rec(ev), rec_apply(ev);  // pre-faulted: no page fault while recording
        const OsCounters c0 = OsCounters::now();
        PassResult r = pass_threaded<Mgr>(d, rate, &rec, &rec_apply);
        const OsCounters c1 = OsCounters::now();
        if (r.fp != fp_ref) { std::fprintf(stderr, "MISMATCH paced\n"); return 1; }
        char name[64];
        std::snprintf(name, sizeof name, "tick_to_book@%.1fM/s", rate / 1e6);
        std::printf("PACED target=%.2f achieved=%.2f Mmsg/s  os: minor_faults=%ld major_faults=%ld "
                    "involuntary_ctx_switches=%ld (whole process, whole pass incl. book allocation)\n",
                    rate / 1e6, r.mps, c1.minflt - c0.minflt, c1.majflt - c0.majflt, c1.nivcsw - c0.nivcsw);
        rec.print_summary(name);
        rec.print_histogram(name);
        std::snprintf(name, sizeof name, "book_apply@%.1fM/s", rate / 1e6);
        rec_apply.print_summary(name);
    }
    std::printf("CHECKS all passes: 0 failed events, identical final books, std and flat books agree (fp=%016llx)\n",
                static_cast<unsigned long long>(fp_ref));
    return 0;
}


// ------------------------------------------------------------------ real data
// `real <file|-> <pass> ...` streams a real NASDAQ BinaryFILE (e.g. the output
// of `gunzip -c day.gz`, possibly truncated) in 4 MB chunks: the day is never
// held in memory or on disk uncompressed.
//   inline        decode + book on one thread. Throughput = messages / time
//                 spent inside parse+apply only (time waiting for gunzip is
//                 excluded). Also: per-type counts, books touched, errors,
//                 top-of-book snapshots of liquid symbols every 10 simulated
//                 minutes, crossed-book count.
//   inline-lat    same, plus per-message decode+book latency (no queue):
//                 timer read before parse_message, after apply.
//   paced <rate>  producer (decode) -> SPSC -> consumer (book), open-loop at
//                 <rate> msgs/s, per-message decode + queue + book latency
//                 (the same definition as `bench`).
// Trailing args: <max_events_hint> (pre-faults the latency buffers) and
// <order_capacity> (default 4 Mi live orders).
struct RealCounts {
    std::uint64_t by_type[256] = {};
    std::uint64_t frames = 0, unknown = 0, bad_length = 0;
};

struct SymbolTable {
    char name[65536][9] = {};
    std::vector<std::uint16_t> locates;  // every locate seen in a Stock Directory
};

template <typename Sink>
struct RealHandler : EventBuilder<Sink> {
    SymbolTable* syms;
    FastBookManager* mgr;
    RealHandler(Sink& s, SymbolTable* t, FastBookManager* m) : EventBuilder<Sink>(s), syms(t), mgr(m) {}
    void on_stock_directory(const itch::StockDirectory& m) {
        ++this->ignored;
        if (!syms->name[m.h.locate][0]) syms->locates.push_back(m.h.locate);
        std::memcpy(syms->name[m.h.locate], m.stock, 8);
        for (int i = 7; i >= 0 && syms->name[m.h.locate][i] == ' '; --i) syms->name[m.h.locate][i] = 0;
        if (mgr) mgr->prepare(m.h.locate);   // pre-size level arrays, as a production handler does at start of day
    }
};

static void hms(std::uint64_t ns, char* out) {
    const std::uint64_t s = ns / 1000000000ull;
    std::snprintf(out, 32, "%02llu:%02llu:%02llu", (unsigned long long)(s / 3600), (unsigned long long)(s / 60 % 60),
                  (unsigned long long)(s % 60));
}

static int cmd_real(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: %s real <file|-> inline|inline-lat|paced <rate> [events_hint] [capacity]\n", argv[0]); return 2; }
    std::FILE* in = std::strcmp(argv[2], "-") == 0 ? stdin : std::fopen(argv[2], "rb");
    if (!in) { std::perror(argv[2]); return 1; }
    const std::string pass = argv[3];
    int ai = 4;
    double rate = 0;
    if (pass == "paced") rate = ai < argc ? std::strtod(argv[ai++], nullptr) : 1e6;
    const std::size_t hint = ai < argc ? std::strtoull(argv[ai++], nullptr, 10) : 0;
    const std::uint32_t cap = ai < argc ? static_cast<std::uint32_t>(std::strtoul(argv[ai++], nullptr, 10)) : (1u << 22);
    prefer_fast_core();
    std::printf("CLOCK source=%s ns_per_tick=%.2f read_cost_ns=%.1f\n", tsc::source_name(), tsc::ns_per_tick(),
                tsc::read_cost_ns());

    auto mgr = std::make_unique<FastBookManager>(cap, 1u << 20);
    auto syms = std::make_unique<SymbolTable>();
    RealCounts cnt;
    std::vector<std::uint8_t> chunk(1u << 22);
    std::uint64_t first_ts = 0, last_ts = 0, stream_bytes = 0;
    std::vector<bool> touched(65536, false);
    double busy_s = 0;

    // ---- sanity snapshots (inline passes only)
    const bool snap_on = pass != "paced";
    constexpr std::uint64_t kSnapEvery = 600ull * 1000000000ull;
    std::uint64_t next_snap = 0;
    static const char* kWatch[] = {"AAPL", "MSFT", "SPY", "QQQ", "TSLA", "NVDA"};
    std::uint64_t crossed_total = 0, locked_total = 0, two_sided_total = 0, snaps = 0;
    auto find_locate = [&](const char* name) -> int {
        for (std::uint16_t l : syms->locates) if (std::strcmp(syms->name[l], name) == 0) return l;
        return -1;
    };
    auto snapshot = [&](std::uint64_t ts) {
        char t[32]; hms(ts, t);
        ++snaps;
        std::uint64_t cr = 0, lk = 0, ts2 = 0;
        for (std::uint16_t l : syms->locates) {
            const std::uint32_t b = mgr->best_bid(l), a = mgr->best_ask(l);
            if (b && a) {
                ++ts2;
                if (b > a) {
                    ++cr;
                    if (cr <= 3) std::printf("SNAP   crossed: %-8s bid=%.4f ask=%.4f\n", syms->name[l], b / 1e4, a / 1e4);
                } else if (b == a) ++lk;
            }
        }
        crossed_total += cr; locked_total += lk; two_sided_total += ts2;
        std::printf("SNAP %s  two-sided books=%llu crossed=%llu locked=%llu\n", t, (unsigned long long)ts2,
                    (unsigned long long)cr, (unsigned long long)lk);
        for (const char* w : kWatch) {
            const int l = find_locate(w);
            if (l < 0) continue;
            const std::uint32_t b = mgr->best_bid(static_cast<std::uint16_t>(l)), a = mgr->best_ask(static_cast<std::uint16_t>(l));
            std::printf("SNAP   %-5s locate=%-5d bid=%10.4f ask=%10.4f spread=%9.4f orders=%zu bid_levels=%zu ask_levels=%zu\n", w, l,
                        b / 1e4, a / 1e4, (a && b) ? (static_cast<double>(a) - b) / 1e4 : 0.0,
                        mgr->order_count(static_cast<std::uint16_t>(l)),
                        mgr->level_count(static_cast<std::uint16_t>(l), 0), mgr->level_count(static_cast<std::uint16_t>(l), 1));
        }
    };

    LatencyRecorder rec(pass == "inline" ? 0 : hint), rec_apply(pass == "paced" ? hint : 0);
    std::uint64_t t_msg0 = 0;   // inline-lat: stamp before decode

    // ---- inline passes
    auto inline_sink = [&](const BookEvent& e) {
        if (pass == "inline-lat") {
            mgr->apply(e);
            rec.add(tsc::now() - t_msg0);
        } else {
            mgr->apply(e);
        }
        touched[e.locate] = true;
        last_ts = e.itch_ts;
        if (snap_on && e.itch_ts >= next_snap) {
            if (next_snap == 0) next_snap = (e.itch_ts / kSnapEvery) * kSnapEvery;
            snapshot(e.itch_ts);
            next_snap += kSnapEvery;
        }
    };

    if (pass == "inline" || pass == "inline-lat") {
        RealHandler<decltype(inline_sink)> h(inline_sink, syms.get(), mgr.get());
        const bool lat = pass == "inline-lat";
        auto frame = [&](const std::uint8_t* m, std::size_t len) {
            ++cnt.frames;
            if (len) ++cnt.by_type[m[0]];
            if (lat) t_msg0 = tsc::now();
            switch (itch::parse_message(m, len, h)) {
                case itch::ParseStatus::Ok: break;
                case itch::ParseStatus::Unknown: ++cnt.unknown; break;
                case itch::ParseStatus::BadLength: ++cnt.bad_length; break;
            }
        };
        itch::FrameSplitter<decltype(frame)> fs(frame);
        for (;;) {
            const std::size_t n = std::fread(chunk.data(), 1, chunk.size(), in);
            if (n == 0) break;
            stream_bytes += n;
            if (!first_ts && n >= 11) first_ts = itch::be48(chunk.data() + 2 + 5);
            auto t0 = Clock::now();
            fs.feed(chunk.data(), n);
            busy_s += secs(t0, Clock::now());
        }
        std::printf("STREAM bytes=%llu frames=%llu truncated_tail_bytes=%zu\n", (unsigned long long)stream_bytes,
                    (unsigned long long)cnt.frames, fs.pending());
        std::printf("COVERAGE first_event_ts=");
        char a[32]; hms(first_ts, a); std::printf("%s (S msg)  last_event_ts=", a);
        hms(last_ts, a); std::printf("%s\n", a);
        std::printf("TYPES");
        for (int t = 0; t < 256; ++t) if (cnt.by_type[t]) std::printf(" %c=%llu", t, (unsigned long long)cnt.by_type[t]);
        std::printf("\n");
        std::uint64_t nt = 0;
        for (bool b : touched) nt += b;
        std::printf("PARSE ok=%llu unknown_type=%llu bad_length=%llu  book_events=%llu book_errors=%llu\n",
                    (unsigned long long)(cnt.frames - cnt.unknown - cnt.bad_length), (unsigned long long)cnt.unknown,
                    (unsigned long long)cnt.bad_length, (unsigned long long)h.events, (unsigned long long)mgr->errors());
        std::printf("BOOKS symbols_in_directory=%zu books_touched=%llu peak_live_orders=%zu live_orders_at_end=%zu capacity=%u\n",
                    syms->locates.size(), (unsigned long long)nt, mgr->peak_orders(), mgr->total_orders(), cap);
        std::printf("SANITY snapshots=%llu two_sided_book_observations=%llu crossed=%llu locked=%llu\n",
                    (unsigned long long)snaps, (unsigned long long)two_sided_total, (unsigned long long)crossed_total,
                    (unsigned long long)locked_total);
        if (pass == "inline")
            std::printf("THROUGHPUT inline(real)  frames=%llu busy_s=%.2f %.2f Mmsg/s  (time spent in parse+apply only; "
                        "decompression wait excluded; includes the cheap snapshot check)\n",
                        (unsigned long long)cnt.frames, busy_s, static_cast<double>(cnt.frames) / busy_s / 1e6);
        else {
            rec.print_summary("real_decode_to_book(no queue)");
            rec.print_histogram("real_decode_to_book(no queue)");
        }
        return mgr->errors() ? 1 : 0;
    }

    if (pass == "paced") {
        auto q = std::make_unique<Queue>();
        const double tick_ns = tsc::ns_per_tick();
        const double period_ticks = rate > 0 ? 1e9 / rate / tick_ns : 0;
        std::thread consumer([&] {
            prefer_fast_core();
            bool done = false;
            auto handle = [&](const BookEvent& e) {
                if (e.type == 0) { done = true; return; }
                const std::uint64_t a0 = tsc::now();
                mgr->apply(e);
                const std::uint64_t a1 = tsc::now();
                rec.add(a1 - e.t_enqueue);
                rec_apply.add(a1 - a0);
            };
            while (!done) q->consume_all(handle);
        });
        std::uint64_t stamp = 0, start = 0;
        auto sink = [&](const BookEvent& e) {
            BookEvent c = e;
            c.t_enqueue = stamp;
            last_ts = e.itch_ts;
            while (!q->try_push(c)) {}
        };
        RealHandler<decltype(sink)> h(sink, syms.get(), nullptr);  // no prepare(): book is owned by the consumer thread
        auto frame = [&](const std::uint8_t* m, std::size_t len) {
            if (period_ticks > 0) {
                const auto due = start + static_cast<std::uint64_t>(static_cast<double>(cnt.frames) * period_ticks);
                while (tsc::now() < due) {}
            }
            ++cnt.frames;
            if (len) ++cnt.by_type[m[0]];
            stamp = tsc::now();
            switch (itch::parse_message(m, len, h)) {
                case itch::ParseStatus::Ok: break;
                case itch::ParseStatus::Unknown: ++cnt.unknown; break;
                case itch::ParseStatus::BadLength: ++cnt.bad_length; break;
            }
        };
        itch::FrameSplitter<decltype(frame)> fs(frame);
        auto w0 = Clock::now();
        start = tsc::now();
        // Small reads (256 KB ~ 8,000 messages). Whenever fread() had to wait for
        // gunzip, the schedule is re-based to "now": a stall of the SOURCE is not
        // a burst to catch up (that would only measure the queue filling), while a
        // stall of the consumer inside a chunk is still measured as queueing.
        const std::size_t read_size = 256u << 10;
        for (;;) {
            const std::size_t n = std::fread(chunk.data(), 1, read_size, in);
            if (n == 0) break;
            stream_bytes += n;
            if (period_ticks > 0) {
                const std::uint64_t now = tsc::now();
                const std::uint64_t due = start + static_cast<std::uint64_t>(static_cast<double>(cnt.frames) * period_ticks);
                if (now > due) start += now - due;
            }
            fs.feed(chunk.data(), n);
        }
        BookEvent end{};
        while (!q->try_push(end)) {}
        consumer.join();
        const double wall = secs(w0, Clock::now());
        const OsCounters oc = OsCounters::now();
        std::printf("STREAM bytes=%llu frames=%llu truncated_tail_bytes=%zu\n", (unsigned long long)stream_bytes,
                    (unsigned long long)cnt.frames, fs.pending());
        std::printf("PACED target=%.2f Mmsg/s achieved=%.2f Mmsg/s wall=%.1fs book_events=%llu book_errors=%llu "
                    "os(whole run): minor_faults=%ld involuntary_ctx_switches=%ld\n",
                    rate / 1e6, static_cast<double>(cnt.frames) / wall / 1e6, wall, (unsigned long long)mgr->applied(),
                    (unsigned long long)mgr->errors(), oc.minflt, oc.nivcsw);
        char nm[64];
        std::snprintf(nm, sizeof nm, "real_tick_to_book@%.1fM/s", rate / 1e6);
        rec.print_summary(nm);
        rec.print_histogram(nm);
        std::snprintf(nm, sizeof nm, "real_book_apply@%.1fM/s", rate / 1e6);
        rec_apply.print_summary(nm);
        return mgr->errors() ? 1 : 0;
    }
    std::fprintf(stderr, "unknown pass %s\n", pass.c_str());
    return 2;
}

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "gen") == 0) return cmd_gen(argc, argv);
    if (argc >= 3 && std::strcmp(argv[1], "bench") == 0) return cmd_bench<FastBookManager>(argc, argv, "flat");
    if (argc >= 3 && std::strcmp(argv[1], "real") == 0) return cmd_real(argc, argv);
    if (argc >= 3 && std::strcmp(argv[1], "bench-std") == 0) return cmd_bench<BookManager>(argc, argv, "std");
    std::fprintf(stderr,
                 "usage: %s gen <file> [messages] [stocks] [seed]\n"
                 "       %s bench     <file> [rate_msgs_per_s ...]   (flat, allocation-free book)\n"
                 "       %s real <file|-> inline|inline-lat|paced <rate> [events_hint] [capacity]   (real NASDAQ stream)\n"
                 "       %s bench-std <file> [rate_msgs_per_s ...]   (std::map/list/unordered_map book)\n",
                 argv[0], argv[0], argv[0], argv[0]);
    return 2;
}
