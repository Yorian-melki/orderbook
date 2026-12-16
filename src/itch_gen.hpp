#ifndef ITCH_GEN_HPP
#define ITCH_GEN_HPP

// Synthetic ITCH 5.0 stream generator.
//
// Real NASDAQ sample days (emi.nasdaq.com) are several GB compressed, so the
// pipeline is benchmarked on a synthetic stream instead. It uses the exact
// ITCH 5.0 binary layouts and BinaryFILE framing, but the order flow is
// random, NOT a replay of a real market day: message mix, price levels and
// sizes are chosen by the parameters below.
//
// Every message is valid: executes/cancels/deletes/replaces only reference
// live orders and never remove more shares than rest. The generator keeps its
// own model of the live orders, so tests can compare the feed handler's final
// books with `expected`.
//
// Uses its own splitmix64 PRNG (not <random> distributions, whose output
// differs between standard libraries) so a seed gives the same bytes on
// every platform.

#include "itch.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

namespace orderbook::itch {

struct GenParams {
    std::uint64_t messages = 1'000'000;  // order-flow messages (after the directory)
    std::uint16_t stocks = 50;
    std::uint64_t seed = 42;
    // Cap on resting orders per stock: above it, an "add" draw becomes a
    // delete, so the book reaches a steady state instead of growing forever
    // (on a real day adds and deletes roughly balance).
    std::uint32_t max_live_per_stock = 1000;
};

struct ExpectedBook {
    std::uint64_t orders = 0;
    std::uint64_t bid_shares = 0, ask_shares = 0;
    std::uint32_t best_bid = 0;  // 0 = no bids
    std::uint32_t best_ask = 0;  // 0 = no asks
};

struct GenResult {
    std::vector<std::uint8_t> bytes;           // [len16][msg] frames
    std::uint64_t frames = 0;
    std::uint64_t count_by_type[128] = {};
    std::vector<ExpectedBook> expected;        // index = stock locate
};

class Generator {
public:
    explicit Generator(GenParams p) : p_(p), rng_(p.seed) {}

    GenResult run() {
        GenResult r;
        r.bytes.reserve(static_cast<std::size_t>(p_.messages) * 36);
        std::uint64_t ts = 4ULL * 3600 * 1'000'000'000ULL;  // 04:00 pre-market
        emit(r, write_system_event(buf_, ts, 'O'));
        mids_.resize(p_.stocks + 1u);
        syms_.resize(p_.stocks + 1u);
        for (std::uint16_t loc = 1; loc <= p_.stocks; ++loc) {
            char sym[9];
            std::snprintf(sym, sizeof sym, "SYN%04u", loc);
            syms_[loc] = sym;
            mids_[loc] = static_cast<std::uint32_t>((10 + next() % 490) * 10000);  // $10..$500
            emit(r, write_stock_directory(buf_, loc, ts, sym));
        }
        ts = 9ULL * 3600 * 1'000'000'000ULL + 30ULL * 60 * 1'000'000'000ULL;  // 09:30
        emit(r, write_system_event(buf_, ts, 'Q'));

        for (std::uint64_t i = 0; i < p_.messages; ++i) {
            ts += next() % 2000;  // 0..2 us between messages
            const std::uint64_t roll = next() % 100;
            const bool full = live_.size() >= std::size_t{p_.max_live_per_stock} * p_.stocks;
            if (live_.empty() || (roll < 45 && !full)) add(r, ts);
            else if (roll < 45) del(r, ts);
            else if (roll < 70) del(r, ts);
            else if (roll < 80) cancel(r, ts);
            else if (roll < 88) execute(r, ts, roll < 86);
            else if (roll < 96) replace(r, ts);
            else trade(r, ts);
        }
        emit(r, write_system_event(buf_, ts + 1, 'M'));
        emit(r, write_system_event(buf_, ts + 2, 'E'));

        r.expected.assign(p_.stocks + 1u, ExpectedBook{});
        for (auto& kv : info_) {
            const Live& o = kv.second;
            ExpectedBook& e = r.expected[o.locate];
            ++e.orders;
            if (o.side == 'B') {
                e.bid_shares += o.shares;
                e.best_bid = std::max(e.best_bid, o.price);
            } else {
                e.ask_shares += o.shares;
                e.best_ask = e.best_ask == 0 ? o.price : std::min(e.best_ask, o.price);
            }
        }
        return r;
    }

private:
    struct Live { std::uint16_t locate; char side; std::uint32_t shares; std::uint32_t price; std::size_t slot; };

    GenParams p_;
    std::uint64_t rng_;
    std::uint8_t buf_[64];
    std::uint64_t next_ref_ = 1, next_match_ = 1;
    std::vector<std::uint32_t> mids_;
    std::vector<std::string> syms_;
    std::vector<std::uint64_t> live_;                 // live refs, for O(1) random pick
    std::unordered_map<std::uint64_t, Live> info_;    // ref -> state

    std::uint64_t next() {  // splitmix64
        std::uint64_t z = (rng_ += 0x9E3779B97F4A7C15ULL);
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        return z ^ (z >> 31);
    }
    void emit(GenResult& r, std::size_t len) {
        const std::size_t off = r.bytes.size();
        r.bytes.resize(off + 2 + len);
        put16(r.bytes.data() + off, static_cast<std::uint16_t>(len));
        std::memcpy(r.bytes.data() + off + 2, buf_, len);
        ++r.frames;
        ++r.count_by_type[buf_[0]];
    }
    std::uint64_t pick() { return live_[next() % live_.size()]; }
    void forget(std::uint64_t ref) {
        Live& o = info_[ref];
        const std::uint64_t last = live_.back();
        live_[o.slot] = last;
        info_[last].slot = o.slot;
        live_.pop_back();
        info_.erase(ref);
    }
    void remember(std::uint64_t ref, std::uint16_t loc, char side, std::uint32_t sh, std::uint32_t px) {
        info_[ref] = Live{loc, side, sh, px, live_.size()};
        live_.push_back(ref);
    }
    std::uint32_t price_for(std::uint16_t loc, char side) {
        const std::uint32_t ticks = static_cast<std::uint32_t>(1 + next() % 50);  // 1..50 cents from mid
        return side == 'B' ? mids_[loc] - ticks * 100 : mids_[loc] + ticks * 100;
    }

    void add(GenResult& r, std::uint64_t ts) {
        const std::uint16_t loc = static_cast<std::uint16_t>(1 + next() % p_.stocks);
        const char side = (next() & 1) ? 'B' : 'S';
        const std::uint32_t sh = static_cast<std::uint32_t>(100 * (1 + next() % 10));
        const std::uint32_t px = price_for(loc, side);
        const std::uint64_t ref = next_ref_++;
        const bool mpid = next() % 10 == 0;
        emit(r, write_add(buf_, loc, ts, ref, side, sh, syms_[loc].c_str(), px, mpid ? "SYNM" : nullptr));
        remember(ref, loc, side, sh, px);
    }
    void del(GenResult& r, std::uint64_t ts) {
        const std::uint64_t ref = pick();
        emit(r, write_delete(buf_, info_[ref].locate, ts, ref));
        forget(ref);
    }
    void cancel(GenResult& r, std::uint64_t ts) {
        const std::uint64_t ref = pick();
        Live& o = info_[ref];
        const std::uint32_t q = static_cast<std::uint32_t>(1 + next() % o.shares);
        emit(r, write_cancel(buf_, o.locate, ts, ref, q));
        o.shares -= q;
        if (o.shares == 0) forget(ref);
    }
    void execute(GenResult& r, std::uint64_t ts, bool plain) {
        const std::uint64_t ref = pick();
        Live& o = info_[ref];
        const std::uint32_t q = static_cast<std::uint32_t>(1 + next() % o.shares);
        if (plain) emit(r, write_executed(buf_, o.locate, ts, ref, q, next_match_++));
        else emit(r, write_executed_with_price(buf_, o.locate, ts, ref, q, next_match_++, o.price));
        o.shares -= q;
        if (o.shares == 0) forget(ref);
    }
    void replace(GenResult& r, std::uint64_t ts) {
        const std::uint64_t ref = pick();
        const Live o = info_[ref];
        const std::uint32_t sh = static_cast<std::uint32_t>(100 * (1 + next() % 10));
        const std::uint32_t px = price_for(o.locate, o.side);
        const std::uint64_t neu = next_ref_++;
        emit(r, write_replace(buf_, o.locate, ts, ref, neu, sh, px));
        forget(ref);
        remember(neu, o.locate, o.side, sh, px);
    }
    void trade(GenResult& r, std::uint64_t ts) {
        const std::uint16_t loc = static_cast<std::uint16_t>(1 + next() % p_.stocks);
        emit(r, write_trade(buf_, loc, ts, 'B', 100, syms_[loc].c_str(), mids_[loc], next_match_++));
    }
};

} // namespace orderbook::itch

#endif // ITCH_GEN_HPP
