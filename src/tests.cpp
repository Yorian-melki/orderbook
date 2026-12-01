// Unit tests. Uses its own CHECK macro (not assert) so the checks still run
// when compiled with -O3 -DNDEBUG.
#include "matching_engine.hpp"
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <vector>

using namespace orderbook;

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

using Queue = std::vector<std::pair<uint64_t, uint32_t>>;

static Order make_order(uint64_t id, OrderType type, Side side, double price, uint32_t qty) {
    Order o{};
    o.id = id;
    o.type = type;
    o.side = side;
    o.price = price;
    o.quantity = qty;
    return o;
}
static Order limit(uint64_t id, Side s, double p, uint32_t q) { return make_order(id, OrderType::Limit, s, p, q); }
static Order market(uint64_t id, Side s, uint32_t q) { return make_order(id, OrderType::Market, s, 0.0, q); }

// 1. Crossing limit orders trade at the resting price; book ends empty.
static void test_crossing_limit_orders() {
    MatchingEngine e;
    auto r1 = e.process_order(limit(1, Side::Sell, 100.0, 10));
    CHECK(r1.accepted && r1.trades.empty() && r1.rested_quantity == 10);
    auto r2 = e.process_order(limit(2, Side::Buy, 100.0, 10));
    CHECK(r2.accepted && r2.trades.size() == 1);
    CHECK(r2.trades[0].price == 100.0 && r2.trades[0].quantity == 10);
    CHECK(r2.trades[0].buy_order_id == 2 && r2.trades[0].sell_order_id == 1);
    CHECK(r2.rested_quantity == 0);
    CHECK(!e.has_bids() && !e.has_asks() && e.book().order_count() == 0);
    std::puts("PASS 1  crossing limit orders match");
}

// 2. Non-crossing limit order rests; nothing trades.
static void test_non_crossing_rests() {
    MatchingEngine e;
    e.process_order(limit(1, Side::Sell, 100.0, 10));
    auto r = e.process_order(limit(2, Side::Buy, 99.0, 10));
    CHECK(r.accepted && r.trades.empty() && r.rested_quantity == 10);
    CHECK(e.best_bid() == 99.0 && e.best_ask() == 100.0);
    CHECK(e.book().order_count() == 2);
    std::puts("PASS 2  non-crossing limit order rests, no trade");
}

// 3. Execution price is the resting order's price (buyer with limit 102 pays 100).
static void test_trade_at_resting_price() {
    MatchingEngine e;
    e.process_order(limit(1, Side::Sell, 100.0, 5));
    auto r = e.process_order(limit(2, Side::Buy, 102.0, 5));
    CHECK(r.trades.size() == 1 && r.trades[0].price == 100.0);
    MatchingEngine e2;
    e2.process_order(limit(1, Side::Buy, 100.0, 5));
    auto r2 = e2.process_order(limit(2, Side::Sell, 98.0, 5));
    CHECK(r2.trades.size() == 1 && r2.trades[0].price == 100.0);
    std::puts("PASS 3  trade at the resting order's price");
}

// 4. Price priority: the better price trades first, whatever the arrival order.
static void test_price_priority() {
    MatchingEngine e;
    e.process_order(limit(1, Side::Sell, 101.0, 5)); // arrives first, worse price
    e.process_order(limit(2, Side::Sell, 100.0, 5)); // arrives second, better price
    auto r = e.process_order(limit(3, Side::Buy, 101.0, 5));
    CHECK(r.trades.size() == 1 && r.trades[0].sell_order_id == 2 && r.trades[0].price == 100.0);
    MatchingEngine b;
    b.process_order(limit(1, Side::Buy, 99.0, 5));
    b.process_order(limit(2, Side::Buy, 100.0, 5));
    auto rb = b.process_order(limit(3, Side::Sell, 99.0, 5));
    CHECK(rb.trades.size() == 1 && rb.trades[0].buy_order_id == 2 && rb.trades[0].price == 100.0);
    std::puts("PASS 4  price priority (best price first, both sides)");
}

// 5. Time priority: at the same price, first in, first out.
static void test_time_priority() {
    MatchingEngine e;
    e.process_order(limit(1, Side::Sell, 100.0, 5)); // A
    e.process_order(limit(2, Side::Sell, 100.0, 5)); // B
    auto r = e.process_order(limit(3, Side::Buy, 100.0, 5));
    CHECK(r.trades.size() == 1 && r.trades[0].sell_order_id == 1);
    CHECK((e.book().queue_at(Side::Sell, 100.0) == Queue{{2, 5}}));
    std::puts("PASS 5  time priority (FIFO at one price)");
}

// 6. Partial fill: the resting remainder keeps its place at the head of the queue.
static void test_partial_fill_keeps_priority() {
    MatchingEngine e;
    e.process_order(limit(1, Side::Sell, 100.0, 10)); // A
    e.process_order(limit(2, Side::Sell, 100.0, 10)); // B
    auto r1 = e.process_order(limit(3, Side::Buy, 100.0, 3));
    CHECK(r1.trades.size() == 1 && r1.trades[0].sell_order_id == 1 && r1.trades[0].quantity == 3);
    CHECK((e.book().queue_at(Side::Sell, 100.0) == Queue{{1, 7}, {2, 10}}));
    auto r2 = e.process_order(limit(4, Side::Buy, 100.0, 10));
    CHECK(r2.trades.size() == 2);
    CHECK(r2.trades[0].sell_order_id == 1 && r2.trades[0].quantity == 7);
    CHECK(r2.trades[1].sell_order_id == 2 && r2.trades[1].quantity == 3);
    CHECK((e.book().queue_at(Side::Sell, 100.0) == Queue{{2, 7}}));
    std::puts("PASS 6  partial fill keeps remaining quantity and queue position");
}

// 7. A limit order that partly crosses rests its remainder at its own price.
static void test_limit_remainder_rests() {
    MatchingEngine e;
    e.process_order(limit(1, Side::Sell, 100.0, 4));
    auto r = e.process_order(limit(2, Side::Buy, 101.0, 10));
    CHECK(r.trades.size() == 1 && r.trades[0].quantity == 4);
    CHECK(r.rested_quantity == 6);
    CHECK(!e.has_asks() && e.best_bid() == 101.0);
    CHECK((e.book().queue_at(Side::Buy, 101.0) == Queue{{2, 6}}));
    std::puts("PASS 7  limit remainder rests at its own price");
}

// 8. Market order sweeps several levels in price order.
static void test_market_order_sweeps() {
    MatchingEngine e;
    e.process_order(limit(1, Side::Sell, 100.0, 5));
    e.process_order(limit(2, Side::Sell, 101.0, 5));
    e.process_order(limit(3, Side::Sell, 102.0, 5));
    auto r = e.process_order(market(4, Side::Buy, 12));
    CHECK(r.accepted && r.trades.size() == 3);
    CHECK(r.trades[0].price == 100.0 && r.trades[0].quantity == 5);
    CHECK(r.trades[1].price == 101.0 && r.trades[1].quantity == 5);
    CHECK(r.trades[2].price == 102.0 && r.trades[2].quantity == 2);
    CHECK(e.best_ask() == 102.0 && (e.book().queue_at(Side::Sell, 102.0) == Queue{{3, 3}}));
    std::puts("PASS 8  market order sweeps multiple levels");
}

// 9. Market order: empty book gives no trade; unfilled remainder is dropped, never rested.
static void test_market_order_remainder_dropped() {
    MatchingEngine e;
    auto r0 = e.process_order(market(1, Side::Buy, 10));
    CHECK(r0.accepted && r0.trades.empty() && r0.rested_quantity == 0);
    auto r1 = e.process_order(market(2, Side::Sell, 10));
    CHECK(r1.accepted && r1.trades.empty());
    CHECK(e.book().order_count() == 0);
    e.process_order(limit(3, Side::Sell, 100.0, 4));
    auto r2 = e.process_order(market(4, Side::Buy, 10));
    CHECK(r2.trades.size() == 1 && r2.trades[0].quantity == 4 && r2.rested_quantity == 0);
    CHECK(!e.has_bids() && !e.has_asks() && e.book().order_count() == 0);
    std::puts("PASS 9  market order: no trade on empty book, remainder dropped");
}

// 10. Cancel: removes the order, removes an emptied level, unknown/double cancel return false.
static void test_cancel() {
    MatchingEngine e;
    e.process_order(limit(1, Side::Buy, 100.0, 10));
    e.process_order(limit(2, Side::Buy, 99.0, 10));
    CHECK(e.book().bid_level_count() == 2);
    CHECK(e.cancel_order(1));
    CHECK(e.book().bid_level_count() == 1 && e.best_bid() == 99.0);
    CHECK(!e.cancel_order(1));   // already cancelled
    CHECK(!e.cancel_order(999)); // never existed
    CHECK(e.cancel_order(2));
    CHECK(!e.has_bids() && e.book().order_count() == 0);
    std::puts("PASS 10 cancel removes order and empty level; unknown ID returns false");
}

// 11. Cancel in the middle of a queue keeps FIFO order of the others.
static void test_cancel_middle_keeps_fifo() {
    MatchingEngine e;
    for (uint64_t id = 1; id <= 4; ++id) e.process_order(limit(id, Side::Sell, 100.0, 5));
    CHECK(e.cancel_order(2));
    CHECK((e.book().queue_at(Side::Sell, 100.0) == Queue{{1, 5}, {3, 5}, {4, 5}}));
    auto r = e.process_order(limit(9, Side::Buy, 100.0, 10));
    CHECK(r.trades.size() == 2 && r.trades[0].sell_order_id == 1 && r.trades[1].sell_order_id == 3);
    std::puts("PASS 11 cancel in the middle of a queue keeps FIFO of the others");
}

// 12. Duplicate ID: refused BEFORE matching. No trade, book unchanged.
//     Old bug (commit e9d6955), on this exact scenario: the new order 7 traded
//     4 lots with order 8, then its 6-lot remainder could not rest (ID 7 still
//     resting) and was silently dropped.
static void test_duplicate_id_rejected() {
    MatchingEngine e;
    e.process_order(limit(7, Side::Buy, 98.0, 4));    // order 7 resting, does not cross 99
    e.process_order(limit(8, Side::Buy, 100.0, 4));
    auto r = e.process_order(limit(7, Side::Sell, 99.0, 10)); // would trade 4 with order 8
    CHECK(!r.accepted && r.reason == RejectReason::DuplicateId);
    CHECK(r.trades.empty() && r.rested_quantity == 0);
    CHECK((e.book().queue_at(Side::Buy, 98.0) == Queue{{7, 4}}));
    CHECK((e.book().queue_at(Side::Buy, 100.0) == Queue{{8, 4}}));
    CHECK(!e.has_asks() && e.book().order_count() == 2);
    // Same for a market order with a resting ID.
    auto rm = e.process_order(market(8, Side::Sell, 1));
    CHECK(!rm.accepted && rm.reason == RejectReason::DuplicateId && rm.trades.empty());
    CHECK(e.book().order_count() == 2);
    // Once an order has left the book (cancelled or fully filled), its ID can be used again.
    CHECK(e.cancel_order(7));
    auto r2 = e.process_order(limit(7, Side::Sell, 101.0, 1));
    CHECK(r2.accepted && r2.trades.empty() && r2.rested_quantity == 1);
    auto r3 = e.process_order(limit(9, Side::Sell, 100.0, 4)); // fully fills order 8
    CHECK(r3.trades.size() == 1 && r3.trades[0].buy_order_id == 8 && !e.book().contains(8));
    auto r4 = e.process_order(limit(8, Side::Buy, 90.0, 2));   // reuse ID 8 after its fill
    CHECK(r4.accepted && r4.trades.empty() && r4.rested_quantity == 2);
    std::puts("PASS 12 duplicate resting ID rejected before matching; ID reusable after cancel or fill");
}

// 13. Invalid input: zero quantity, non-positive or non-finite limit price.
static void test_invalid_orders_rejected() {
    MatchingEngine e;
    e.process_order(limit(1, Side::Sell, 100.0, 5));
    auto r0 = e.process_order(limit(2, Side::Buy, 100.0, 0));
    CHECK(!r0.accepted && r0.reason == RejectReason::ZeroQuantity);
    auto rm0 = e.process_order(market(3, Side::Buy, 0));
    CHECK(!rm0.accepted && rm0.reason == RejectReason::ZeroQuantity);
    auto rp0 = e.process_order(limit(4, Side::Buy, 0.0, 5));
    CHECK(!rp0.accepted && rp0.reason == RejectReason::InvalidPrice);
    auto rpn = e.process_order(limit(5, Side::Buy, -1.0, 5));
    CHECK(!rpn.accepted && rpn.reason == RejectReason::InvalidPrice);
    auto rnan = e.process_order(limit(6, Side::Buy, std::numeric_limits<double>::quiet_NaN(), 5));
    CHECK(!rnan.accepted && rnan.reason == RejectReason::InvalidPrice);
    auto rinf = e.process_order(limit(7, Side::Buy, std::numeric_limits<double>::infinity(), 5));
    CHECK(!rinf.accepted && rinf.reason == RejectReason::InvalidPrice);
    CHECK((e.book().queue_at(Side::Sell, 100.0) == Queue{{1, 5}}) && e.book().order_count() == 1);
    std::puts("PASS 13 zero quantity and invalid limit prices rejected");
}

// 14. Randomised check against a slow, obviously-correct reference model:
//     200,000 random limit / market / cancel operations. After every operation:
//     acceptance, reject reason, every trade, rested quantity and order count
//     are compared. Every 1,000 operations: every queue of every level.
struct RefOrder { uint64_t id; Side side; double price; uint32_t qty; uint64_t seq; };
struct RefBook {
    std::vector<RefOrder> rest;
    uint64_t seq = 0;
    bool has(uint64_t id) const { for (auto& o : rest) if (o.id == id) return true; return false; }
    ExecutionReport process(const Order& in) {
        ExecutionReport rep;
        if (in.quantity == 0) { rep.accepted = false; rep.reason = RejectReason::ZeroQuantity; return rep; }
        if (in.type == OrderType::Limit && !(std::isfinite(in.price) && in.price > 0.0)) {
            rep.accepted = false; rep.reason = RejectReason::InvalidPrice; return rep;
        }
        if (has(in.id)) { rep.accepted = false; rep.reason = RejectReason::DuplicateId; return rep; }
        uint32_t q = in.quantity;
        while (q > 0) {
            int best = -1;
            for (int i = 0; i < (int)rest.size(); ++i) {
                const auto& o = rest[i];
                if (o.side == in.side) continue;
                if (best < 0) { best = i; continue; }
                const auto& b = rest[best];
                bool better = (in.side == Side::Buy) ? (o.price < b.price) : (o.price > b.price);
                if (better || (o.price == b.price && o.seq < b.seq)) best = i;
            }
            if (best < 0) break;
            RefOrder& r = rest[best];
            if (in.type == OrderType::Limit) {
                bool crosses = (in.side == Side::Buy) ? in.price >= r.price : in.price <= r.price;
                if (!crosses) break;
            }
            uint32_t f = std::min(q, r.qty);
            Trade t;
            t.buy_order_id = in.side == Side::Buy ? in.id : r.id;
            t.sell_order_id = in.side == Side::Buy ? r.id : in.id;
            t.price = r.price;
            t.quantity = f;
            rep.trades.push_back(t);
            q -= f; r.qty -= f;
            if (r.qty == 0) rest.erase(rest.begin() + best);
        }
        if (in.type == OrderType::Limit && q > 0) {
            rest.push_back({in.id, in.side, in.price, q, seq++});
            rep.rested_quantity = q;
        }
        return rep;
    }
    bool cancel(uint64_t id) {
        for (size_t i = 0; i < rest.size(); ++i)
            if (rest[i].id == id) { rest.erase(rest.begin() + i); return true; }
        return false;
    }
};

static void test_random_against_reference() {
    std::mt19937_64 rng(12345);
    MatchingEngine e;
    RefBook ref;
    const int OPS = 200000;
    uint64_t trades_seen = 0, rejects_seen = 0, cancels_ok = 0;
    for (int i = 0; i < OPS; ++i) {
        int kind = rng() % 10;
        uint64_t id = rng() % 400; // small ID space: forces duplicates and ID reuse
        if (kind < 2) {
            bool a = e.cancel_order(id), b = ref.cancel(id);
            CHECK(a == b);
            cancels_ok += a;
        } else {
            Side side = (rng() % 2) ? Side::Buy : Side::Sell;
            double price = 95.0 + double(rng() % 11);    // 11 price levels, 95..105
            uint32_t qty = uint32_t(rng() % 20);          // 0..19 (0 = invalid)
            Order o = (kind < 9) ? limit(id, side, price, qty) : market(id, side, qty);
            auto a = e.process_order(o);
            auto b = ref.process(o);
            CHECK(a.accepted == b.accepted && a.reason == b.reason);
            CHECK(a.rested_quantity == b.rested_quantity);
            CHECK(a.trades.size() == b.trades.size());
            for (size_t k = 0; k < a.trades.size(); ++k) {
                CHECK(a.trades[k].buy_order_id == b.trades[k].buy_order_id);
                CHECK(a.trades[k].sell_order_id == b.trades[k].sell_order_id);
                CHECK(a.trades[k].price == b.trades[k].price);
                CHECK(a.trades[k].quantity == b.trades[k].quantity);
            }
            trades_seen += a.trades.size();
            rejects_seen += !a.accepted;
        }
        CHECK(e.book().order_count() == ref.rest.size());
        // Book never crossed after an operation.
        if (e.best_bid() && e.best_ask()) CHECK(*e.best_bid() < *e.best_ask());
        if (i % 1000 == 0) { // full state comparison: every level, queue order and quantity
            for (int p = 95; p <= 105; ++p) {
                for (Side s : {Side::Buy, Side::Sell}) {
                    Queue expect;
                    std::vector<RefOrder> lvl;
                    for (auto& o : ref.rest) if (o.side == s && o.price == p) lvl.push_back(o);
                    std::sort(lvl.begin(), lvl.end(), [](auto& x, auto& y) { return x.seq < y.seq; });
                    for (auto& o : lvl) expect.emplace_back(o.id, o.qty);
                    CHECK(e.book().queue_at(s, double(p)) == expect);
                }
            }
        }
    }
    CHECK(trades_seen > 10000 && rejects_seen > 1000 && cancels_ok > 1000);
    std::printf("PASS 14 200000 random operations identical to reference model "
                "(%llu trades, %llu rejects, %llu cancels)\n",
                (unsigned long long)trades_seen, (unsigned long long)rejects_seen,
                (unsigned long long)cancels_ok);
}

int main() {
    test_crossing_limit_orders();
    test_non_crossing_rests();
    test_trade_at_resting_price();
    test_price_priority();
    test_time_priority();
    test_partial_fill_keeps_priority();
    test_limit_remainder_rests();
    test_market_order_sweeps();
    test_market_order_remainder_dropped();
    test_cancel();
    test_cancel_middle_keeps_fifo();
    test_duplicate_id_rejected();
    test_invalid_orders_rejected();
    test_random_against_reference();
    std::printf("\n=== ALL 14 TESTS PASSED (%d checks) ===\n", g_checks);
    return 0;
}
