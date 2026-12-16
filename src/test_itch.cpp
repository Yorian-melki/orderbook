// Tests for the ITCH 5.0 decoder, the synthetic generator and the feed
// handler (single-thread and producer/consumer through the SPSC queue).
#include "fast_book.hpp"
#include "feed.hpp"
#include "itch.hpp"
#include "itch_gen.hpp"
#include "spsc_queue.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <random>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace orderbook;
using namespace orderbook::itch;

static int g_checks = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "CHECK FAILED %s:%d: %s\n", __FILE__,       \
                         __LINE__, #cond);                                   \
            std::exit(1);                                                    \
        }                                                                    \
    } while (0)

// Records the last message of each kind.
struct Capture : NullHandler {
    SystemEvent se{}; StockDirectory sd{}; AddOrder add{}; OrderExecuted ex{};
    OrderCancel cx{}; OrderDelete dl{}; OrderReplace rp{}; Trade tr{};
    int n = 0, other = 0;
    void on_system_event(const SystemEvent& m) { se = m; ++n; }
    void on_stock_directory(const StockDirectory& m) { sd = m; ++n; }
    void on_add(const AddOrder& m) { add = m; ++n; }
    void on_executed(const OrderExecuted& m) { ex = m; ++n; }
    void on_cancel(const OrderCancel& m) { cx = m; ++n; }
    void on_delete(const OrderDelete& m) { dl = m; ++n; }
    void on_replace(const OrderReplace& m) { rp = m; ++n; }
    void on_trade(const Trade& m) { tr = m; ++n; }
    void on_other(const Header&) { ++other; }
};

// 1. Hand-written bytes of an Add Order, laid out from the spec's offset
//    table (independent of our encoder).
static void test_golden_add_order() {
    const std::uint8_t msg[36] = {
        'A',
        0x00, 0x07,                               // stock locate 7
        0x00, 0x02,                               // tracking 2
        0x00, 0x00, 0x1D, 0x0B, 0x5C, 0x8A,       // ts = 0x1D0B5C8A ns
        0, 0, 0, 0, 0, 0, 0x30, 0x39,             // ref 12345
        'S',
        0x00, 0x00, 0x01, 0x2C,                   // 300 shares
        'A', 'A', 'P', 'L', ' ', ' ', ' ', ' ',
        0x00, 0x1A, 0xB3, 0xF0,                   // price 1,750,000 = $175.0000
    };
    Capture c;
    CHECK(parse_message(msg, sizeof msg, c) == ParseStatus::Ok);
    CHECK(c.add.h.type == 'A' && c.add.h.locate == 7 && c.add.h.tracking == 2);
    CHECK(c.add.h.timestamp == 0x1D0B5C8AULL);
    CHECK(c.add.ref == 12345 && c.add.side == 'S' && c.add.shares == 300);
    CHECK(std::memcmp(c.add.stock, "AAPL    ", 8) == 0);
    CHECK(c.add.price == 1'750'000 && !c.add.has_mpid);
    std::uint8_t enc[64];
    CHECK(write_add(enc, 7, 0x1D0B5C8AULL, 12345, 'S', 300, "AAPL", 1'750'000) == 36);
    enc[3] = 0x00; enc[4] = 0x02;  // encoder writes tracking 0 by default
    CHECK(std::memcmp(enc, msg, 36) == 0);
    std::puts("PASS 1  golden Add Order bytes decode, encoder reproduces them");
}

// 2. Every encoder round-trips and its length matches the spec table.
static void test_roundtrip_all_types() {
    std::uint8_t b[64];
    Capture c;
    const std::uint64_t ts = 34'200'000'000'123ULL;  // 09:30:00.000000123
    std::size_t n;

    n = write_system_event(b, ts, 'Q');
    CHECK(n == message_length('S') && parse_message(b, n, c) == ParseStatus::Ok);
    CHECK(c.se.event_code == 'Q' && c.se.h.timestamp == ts);

    n = write_stock_directory(b, 42, ts, "MSFT");
    CHECK(n == message_length('R') && parse_message(b, n, c) == ParseStatus::Ok);
    CHECK(c.sd.h.locate == 42 && std::memcmp(c.sd.stock, "MSFT    ", 8) == 0 && c.sd.round_lot_size == 100);

    n = write_add(b, 3, ts, 0xFFFFFFFFFFULL, 'B', 4'000'000'000u, "X", 0xFFFFFFFFu, "ABCD");
    CHECK(n == message_length('F') && parse_message(b, n, c) == ParseStatus::Ok);
    CHECK(c.add.h.type == 'F' && c.add.has_mpid && std::memcmp(c.add.mpid, "ABCD", 4) == 0);
    CHECK(c.add.ref == 0xFFFFFFFFFFULL && c.add.shares == 4'000'000'000u && c.add.price == 0xFFFFFFFFu);

    n = write_executed(b, 3, ts, 99, 50, 777);
    CHECK(n == message_length('E') && parse_message(b, n, c) == ParseStatus::Ok);
    CHECK(c.ex.ref == 99 && c.ex.shares == 50 && c.ex.match == 777 && !c.ex.with_price);

    n = write_executed_with_price(b, 3, ts, 99, 50, 778, 1234);
    CHECK(n == message_length('C') && parse_message(b, n, c) == ParseStatus::Ok);
    CHECK(c.ex.with_price && c.ex.price == 1234 && c.ex.printable == 'Y' && c.ex.match == 778);

    n = write_cancel(b, 3, ts, 99, 10);
    CHECK(n == message_length('X') && parse_message(b, n, c) == ParseStatus::Ok);
    CHECK(c.cx.ref == 99 && c.cx.shares == 10);

    n = write_delete(b, 3, ts, 99);
    CHECK(n == message_length('D') && parse_message(b, n, c) == ParseStatus::Ok);
    CHECK(c.dl.ref == 99);

    n = write_replace(b, 3, ts, 99, 100, 300, 5555);
    CHECK(n == message_length('U') && parse_message(b, n, c) == ParseStatus::Ok);
    CHECK(c.rp.orig_ref == 99 && c.rp.new_ref == 100 && c.rp.shares == 300 && c.rp.price == 5555);

    n = write_trade(b, 3, ts, 'S', 200, "XYZ", 4321, 9);
    CHECK(n == message_length('P') && parse_message(b, n, c) == ParseStatus::Ok);
    CHECK(c.tr.side == 'S' && c.tr.shares == 200 && c.tr.price == 4321 && c.tr.match == 9);
    std::puts("PASS 2  all encoders round-trip, lengths match the ITCH 5.0 table");
}

// 3. Malformed streams: unknown type skipped by prefix, wrong length counted,
//    truncated tail detected, never reads past the buffer.
static void test_malformed_stream() {
    std::vector<std::uint8_t> s;
    auto frame = [&](const std::uint8_t* m, std::size_t len) {
        s.push_back(std::uint8_t(len >> 8)); s.push_back(std::uint8_t(len));
        s.insert(s.end(), m, m + len);
    };
    std::uint8_t b[64];
    frame(b, write_delete(b, 1, 1, 5));
    std::uint8_t unknown[5] = {'z', 1, 2, 3, 4};
    frame(unknown, 5);
    write_delete(b, 1, 1, 5);
    frame(b, 10);  // 'D' but only 10 of its 19 bytes framed
    std::uint8_t ok_other[25] = {'H'};  // Stock Trading Action, skipped as "other"
    frame(ok_other, 25);
    frame(b, write_delete(b, 1, 1, 6));
    s.push_back(0); s.push_back(19); s.push_back('D');  // truncated
    Capture c;
    StreamStats st = parse_stream(s.data(), s.size(), c);
    CHECK(st.messages == 3 && st.unknown == 1 && st.bad_length == 1 && st.truncated);
    CHECK(c.dl.ref == 6 && c.other == 1);
    CHECK(st.bytes_consumed == s.size() - 3);
    std::puts("PASS 3  malformed frames counted and skipped, truncation detected");
}

static void push_frame(std::vector<std::uint8_t>& s, const std::uint8_t* m, std::size_t len) {
    s.push_back(std::uint8_t(len >> 8)); s.push_back(std::uint8_t(len));
    s.insert(s.end(), m, m + len);
}

// 4. Scripted scenario through the feed handler: add, partial execute,
//    partial cancel, replace (loses priority), delete.
static void test_feed_scenario() {
    std::vector<std::uint8_t> s;
    std::uint8_t b[64];
    push_frame(s, b, write_add(b, 1, 10, 1, 'B', 500, "T", 100'0000));  // bid 500 @ 100
    push_frame(s, b, write_add(b, 1, 11, 2, 'B', 300, "T", 100'0000));  // bid 300 @ 100 (behind 1)
    push_frame(s, b, write_add(b, 1, 12, 3, 'S', 200, "T", 101'0000));  // ask 200 @ 101
    push_frame(s, b, write_executed(b, 1, 13, 1, 100, 1));              // 1 -> 400
    push_frame(s, b, write_cancel(b, 1, 14, 2, 50));                    // 2 -> 250
    push_frame(s, b, write_replace(b, 1, 15, 1, 4, 400, 100'0000));     // 1 -> 4, back of queue
    push_frame(s, b, write_delete(b, 1, 16, 3));                        // ask gone
    BookManager mgr;
    auto sink = [&](const BookEvent& e) { mgr.apply(e); };
    EventBuilder<decltype(sink)> eb(sink);
    StreamStats st = parse_stream(s.data(), s.size(), eb);
    CHECK(st.messages == 7 && mgr.errors() == 0);
    OrderBook* bk = mgr.get(1);
    CHECK(bk && bk->order_count() == 2 && !bk->has_asks());
    auto q = bk->queue_at(Side::Buy, 100.0);
    CHECK(q.size() == 2);
    CHECK(q[0].first == 2 && q[0].second == 250);
    CHECK(q[1].first == 4 && q[1].second == 400);
    // Executing more than rests is an error and leaves the book unchanged.
    BookEvent over{2, 0, 17, 0, 251, 0, 1, 'E', 0, 0};
    CHECK(!mgr.apply(over) && mgr.errors() == 1 && bk->find(2)->quantity == 250);
    std::puts("PASS 4  scripted add/execute/cancel/replace/delete gives the right queues");
}

static void compare_with_expected(const BookManager& mgr, const GenResult& g, std::uint16_t stocks) {
    std::uint64_t total = 0;
    for (std::uint16_t loc = 1; loc <= stocks; ++loc) {
        const ExpectedBook& e = g.expected[loc];
        const OrderBook* b = mgr.get(loc);
        const std::uint64_t n = b ? b->order_count() : 0;
        CHECK(n == e.orders);
        total += n;
        if (!b) continue;
        CHECK(b->side_quantity(Side::Buy) == e.bid_shares);
        CHECK(b->side_quantity(Side::Sell) == e.ask_shares);
        auto bb = b->best_bid_price();
        auto ba = b->best_ask_price();
        CHECK(bb.has_value() == (e.best_bid != 0));
        CHECK(ba.has_value() == (e.best_ask != 0));
        if (bb) CHECK(*bb == e.best_bid / 10000.0);
        if (ba) CHECK(*ba == e.best_ask / 10000.0);
    }
    CHECK(total == mgr.total_orders());
}

#if defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
#define SLOW_BUILD 1
#endif
#endif
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define SLOW_BUILD 1
#endif
#ifdef SLOW_BUILD
static constexpr std::uint64_t kGenN = 100'000;
#else
static constexpr std::uint64_t kGenN = 1'000'000;
#endif

// 5. Generated stream, single thread: final books equal the generator's model.
static void test_generated_single_thread() {
    GenParams p; p.messages = kGenN; p.stocks = 20; p.seed = 7;
    GenResult g = Generator(p).run();
    BookManager mgr;
    auto sink = [&](const BookEvent& e) { mgr.apply(e); };
    EventBuilder<decltype(sink)> eb(sink);
    StreamStats st = parse_stream(g.bytes.data(), g.bytes.size(), eb);
    CHECK(st.messages == g.frames && st.unknown == 0 && st.bad_length == 0 && !st.truncated);
    CHECK(mgr.errors() == 0);
    compare_with_expected(mgr, g, p.stocks);
    std::printf("PASS 5  %llu generated messages, single thread: books match the model (%zu resting)\n",
                static_cast<unsigned long long>(g.frames), mgr.total_orders());
}

// 6. Same stream through producer thread -> SPSC queue -> consumer thread.
static void test_generated_two_threads() {
    GenParams p; p.messages = kGenN; p.stocks = 20; p.seed = 7;
    GenResult g = Generator(p).run();
    auto q = std::make_unique<SPSCQueue<BookEvent, 4096>>();
    std::uint64_t produced = 0;
    std::thread prod([&] {
        auto sink = [&](const BookEvent& e) { while (!q->try_push(e)) {} };
        EventBuilder<decltype(sink)> eb(sink);
        parse_stream(g.bytes.data(), g.bytes.size(), eb);
        produced = eb.events;
        BookEvent end{}; end.type = 0;  // sentinel
        while (!q->try_push(end)) {}
    });
    BookManager mgr;
    for (;;) {
        BookEvent e;
        if (!q->try_pop(e)) continue;
        if (e.type == 0) break;
        mgr.apply(e);
    }
    prod.join();
    CHECK(mgr.applied() == produced && mgr.errors() == 0);
    compare_with_expected(mgr, g, p.stocks);
    std::printf("PASS 6  same stream via producer/consumer threads + SPSC: identical books\n");
}

// 7. Determinism: same seed -> same bytes; different seed -> different bytes.
static void test_generator_deterministic() {
    GenParams p; p.messages = 10'000; p.stocks = 5; p.seed = 1;
    GenResult a = Generator(p).run(), b = Generator(p).run();
    p.seed = 2;
    GenResult c = Generator(p).run();
    CHECK(a.bytes == b.bytes);
    CHECK(a.bytes != c.bytes);
    std::uint64_t h = 1469598103934665603ULL;  // FNV-1a, printed for cross-platform comparison
    for (auto x : a.bytes) { h ^= x; h *= 1099511628211ULL; }
    std::printf("PASS 7  generator deterministic (seed 1, 10k msgs: %zu bytes, fnv1a=%016llx)\n",
                a.bytes.size(), static_cast<unsigned long long>(h));
}

// 8. Flat book, scripted: same scenario as test 4, same queues.
static void test_flat_scenario() {
    std::vector<std::uint8_t> s;
    std::uint8_t b[64];
    push_frame(s, b, write_add(b, 1, 10, 1, 'B', 500, "T", 100'0000));
    push_frame(s, b, write_add(b, 1, 11, 2, 'B', 300, "T", 100'0000));
    push_frame(s, b, write_add(b, 1, 12, 3, 'S', 200, "T", 101'0000));
    push_frame(s, b, write_executed(b, 1, 13, 1, 100, 1));
    push_frame(s, b, write_cancel(b, 1, 14, 2, 50));
    push_frame(s, b, write_replace(b, 1, 15, 1, 4, 400, 100'0000));
    push_frame(s, b, write_delete(b, 1, 16, 3));
    FastBookManager mgr(1024, 256, 16);
    auto sink = [&](const BookEvent& e) { mgr.apply(e); };
    EventBuilder<decltype(sink)> eb(sink);
    parse_stream(s.data(), s.size(), eb);
    CHECK(mgr.errors() == 0 && mgr.order_count(1) == 2 && mgr.best_ask(1) == 0);
    CHECK(mgr.best_bid(1) == 100'0000 && mgr.side_shares(1, 0) == 650);
    auto q = mgr.queue_at(1, 0, 100'0000);
    CHECK(q.size() == 2 && q[0].first == 2 && q[0].second == 250 && q[1].first == 4 && q[1].second == 400);
    BookEvent over{2, 0, 17, 0, 251, 0, 1, 'E', 0, 0};
    CHECK(!mgr.apply(over) && mgr.errors() == 1 && mgr.shares_of(2) == 250);
    BookEvent dup{2, 0, 18, 0, 10, 100'0000, 1, 'A', 'B', 0};
    CHECK(!mgr.apply(dup) && mgr.order_count(1) == 2);      // duplicate live ref rejected
    std::puts("PASS 8  flat book: scripted scenario gives the same queues as the std book");
}

// 9. Flat book on the generated stream: matches the generator model and the
//    std book exactly (counts, shares, best prices, every level count).
static void test_flat_generated() {
    GenParams p; p.messages = kGenN; p.stocks = 20; p.seed = 7;
    GenResult g = Generator(p).run();
    BookManager ref;
    FastBookManager flat(1u << 18, 1u << 14, 64);
    auto sink = [&](const BookEvent& e) { ref.apply(e); flat.apply(e); };
    EventBuilder<decltype(sink)> eb(sink);
    parse_stream(g.bytes.data(), g.bytes.size(), eb);
    CHECK(ref.errors() == 0 && flat.errors() == 0 && flat.total_orders() == ref.total_orders());
    for (std::uint16_t loc = 1; loc <= p.stocks; ++loc) {
        const ExpectedBook& e = g.expected[loc];
        CHECK(flat.order_count(loc) == e.orders);
        CHECK(flat.side_shares(loc, 0) == e.bid_shares && flat.side_shares(loc, 1) == e.ask_shares);
        CHECK(flat.best_bid(loc) == e.best_bid && flat.best_ask(loc) == e.best_ask);
        const OrderBook* r = ref.get(loc);
        CHECK(r && flat.level_count(loc, 0) == r->bid_level_count() && flat.level_count(loc, 1) == r->ask_level_count());
    }
    std::printf("PASS 9  flat book on %llu generated messages == generator model == std book\n",
                static_cast<unsigned long long>(g.frames));
}

// 10. Open-addressing table under churn: random add/reduce/delete against a
//     std::unordered_map reference, small table so probe chains wrap and
//     backward-shift deletion is exercised.
static void test_flat_hash_churn() {
    FastBookManager flat(512, 4096, 4);
    std::unordered_map<std::uint64_t, std::uint32_t> live;
    std::mt19937_64 rng(3);
    std::vector<std::uint64_t> refs;
    std::uint64_t next_ref = 1;
    for (int i = 0; i < 200000; ++i) {
        const int op = static_cast<int>(rng() % 3);
        if (op == 0 || refs.empty()) {
            if (live.size() >= 500) continue;
            const std::uint64_t ref = next_ref++ * 1024;      // stride: collide on purpose
            const std::uint32_t sh = 1 + static_cast<std::uint32_t>(rng() % 100);
            BookEvent e{ref, 0, 0, 0, sh, static_cast<std::uint32_t>(1000 + rng() % 30) * 100,
                        static_cast<std::uint16_t>(1 + rng() % 3), 'A', (rng() & 1) ? 'B' : 'S', 0};
            CHECK(flat.apply(e));
            live[ref] = sh; refs.push_back(ref);
        } else {
            const std::size_t k = static_cast<std::size_t>(rng() % refs.size());
            const std::uint64_t ref = refs[k];
            const std::uint32_t q = op == 1 ? 1 + static_cast<std::uint32_t>(rng() % live[ref]) : live[ref];
            BookEvent e{ref, 0, 0, 0, q, 0, 0, op == 1 ? 'X' : 'D', 0, 0};
            CHECK(flat.apply(e));
            if (op == 2 || q == live[ref]) { live.erase(ref); refs[k] = refs.back(); refs.pop_back(); }
            else live[ref] -= q;
        }
    }
    CHECK(flat.total_orders() == live.size());
    for (auto& kv : live) CHECK(flat.shares_of(kv.first) == kv.second);
    CHECK(flat.shares_of(7) == -1);
    std::puts("PASS 10 flat book hash table: 200k random add/reduce/delete == std::unordered_map");
}

// 11. Chunked framing (stdin / pipe mode): the same bytes fed in awkward chunk
//     sizes (1, 2, 3, 7, 4093, 65537) give the same frames, events and final
//     books as parse_stream on the whole buffer; a stream cut mid-frame (like a
//     truncated .gz) delivers every complete frame and reports the tail.
static void test_frame_splitter() {
    GenParams p; p.messages = 200'000; p.stocks = 20; p.seed = 11;
    GenResult g = Generator(p).run();
    FastBookManager whole(1u << 17, 1u << 14, 64);
    std::uint64_t whole_frames = 0;
    {
        auto sink = [&](const BookEvent& e) { whole.apply(e); };
        EventBuilder<decltype(sink)> eb(sink);
        whole_frames = parse_stream(g.bytes.data(), g.bytes.size(), eb).messages;
    }
    CHECK(whole_frames == g.frames && whole.errors() == 0);
    for (std::size_t chunk : {std::size_t{1}, std::size_t{2}, std::size_t{3}, std::size_t{7},
                              std::size_t{4093}, std::size_t{65537}}) {
        FastBookManager mgr(1u << 17, 1u << 14, 64);
        auto sink = [&](const BookEvent& e) { mgr.apply(e); };
        EventBuilder<decltype(sink)> eb(sink);
        std::uint64_t ok = 0, bad = 0;
        auto frame = [&](const std::uint8_t* m, std::size_t len) {
            if (parse_message(m, len, eb) == ParseStatus::Ok) ++ok; else ++bad;
        };
        FrameSplitter<decltype(frame)> fs(frame);
        // chunk == 1 on 200k messages (~6 MB) is slow-ish but still well under a second
        for (std::size_t off = 0; off < g.bytes.size(); off += chunk)
            fs.feed(g.bytes.data() + off, std::min(chunk, g.bytes.size() - off));
        CHECK(fs.pending() == 0 && ok == g.frames && bad == 0 && fs.frames() == g.frames);
        CHECK(mgr.errors() == 0 && mgr.total_orders() == whole.total_orders());
        for (std::uint16_t loc = 1; loc <= p.stocks; ++loc) {
            CHECK(mgr.order_count(loc) == whole.order_count(loc));
            CHECK(mgr.best_bid(loc) == whole.best_bid(loc) && mgr.best_ask(loc) == whole.best_ask(loc));
        }
    }
    // truncated: cut inside the last frame, and inside a length prefix
    for (std::size_t cut : {std::size_t{1}, std::size_t{5}, std::size_t{10}}) {
        std::uint64_t n = 0;
        auto frame = [&](const std::uint8_t*, std::size_t) { ++n; };
        FrameSplitter<decltype(frame)> fs(frame);
        const std::size_t size = g.bytes.size() - cut;
        fs.feed(g.bytes.data(), size / 2);
        fs.feed(g.bytes.data() + size / 2, size - size / 2);
        CHECK(fs.pending() > 0 && n == g.frames - 1);
    }
    std::puts("PASS 11 FrameSplitter: 6 chunk sizes (1 B .. 64 KB) == whole-buffer parse; truncated tail reported");
}

int main() {
    test_golden_add_order();
    test_roundtrip_all_types();
    test_malformed_stream();
    test_feed_scenario();
    test_generated_single_thread();
    test_generated_two_threads();
    test_generator_deterministic();
    test_flat_scenario();
    test_flat_generated();
    test_flat_hash_churn();
    test_frame_splitter();
    std::printf("\n=== ALL 11 ITCH/FEED TESTS PASSED (%d checks) ===\n", g_checks);
    return 0;
}
