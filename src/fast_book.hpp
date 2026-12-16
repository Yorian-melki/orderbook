#ifndef FAST_BOOK_HPP
#define FAST_BOOK_HPP

// Allocation-free, market-by-order book for ITCH feeds ("flat" book).
//
// Same semantics as BookManager (feed.hpp) - per-stock FIFO queues per price,
// partial reduce keeps queue position, replace loses it - but the data layout
// follows the well-known fast-book recipe instead of node-based std:: containers:
//
//   * every structure is pre-allocated AND pre-faulted (value-initialised, so
//     each page is touched once at start-up): no malloc, no page fault and no
//     rehash on the hot path;
//   * orders live in a pool (array + free list) and are found by reference
//     through an open-addressing hash table (linear probing, power-of-two
//     size, backward-shift delete, no tombstones);
//   * orders at one price form an intrusive doubly-linked FIFO made of 32-bit
//     pool indices (no per-order heap node);
//   * price levels come from a second pool; each side of a book keeps a sorted
//     array of (price, level) with the BEST price at the END, so the common
//     case (activity near the touch) is a short scan from the back and a cheap
//     insert/erase near the end;
//   * prices are integers (ITCH 1/10000 $), never doubles.
//
// Credit: the pre-allocated order/level pools and "sorted level array, best
// price at the end" come from the CppTrader "optimized" market manager
// (Ivan Shynkarenka, github.com/chronoxor/CppTrader, MIT licence) and from
// WK Selph's "How to Build a Fast Limit Order Book" (2011). This file is an
// independent implementation of those ideas, not copied code.
//
// Capacity: max_orders live orders at the same time (default 1M; a full
// NASDAQ day peaks at a few million, pass a larger value). Exceeding it is
// reported as an error, never a reallocation. Size it to the expected peak:
// the pool + hash table footprint (64 B per order of capacity) is what decides
// how much of the working set stays in cache. On the M1 synthetic benchmark,
// 2^20 capacity gives 16.6 M msg/s inline, 2^18 gives 25 M msg/s.

#include "feed.hpp"
#include <cstdint>
#include <utility>
#include <vector>

namespace orderbook {

class FastBookManager {
public:
    static constexpr std::uint32_t kNil = 0xFFFFFFFFu;

    explicit FastBookManager(std::uint32_t max_orders = 1u << 20,
                             std::uint32_t max_levels = 1u << 18,
                             std::uint32_t max_stocks = 65536)
        : orders_(max_orders), levels_(max_levels), books_(max_stocks) {
        std::uint32_t cap = 1;
        while (cap < 2u * max_orders) cap <<= 1;           // load factor <= 0.5
        table_.assign(cap, Slot{0, kNil});
        mask_ = cap - 1;
        shift_ = 64;
        for (std::uint32_t c = cap; c > 1; c >>= 1) --shift_;
        for (std::uint32_t i = 0; i < max_orders; ++i) orders_[i].next = i + 1 < max_orders ? i + 1 : kNil;
        for (std::uint32_t i = 0; i < max_levels; ++i) levels_[i].next = i + 1 < max_levels ? i + 1 : kNil;
        free_order_ = max_orders ? 0 : kNil;
        free_level_ = max_levels ? 0 : kNil;
    }

    bool apply(const BookEvent& e) {
        bool ok;
        switch (e.type) {
            case 'A': ok = add(e.ref, e.locate, e.side == 'B' ? 0 : 1, e.price, e.shares); break;
            case 'E':
            case 'X': ok = reduce(e.ref, e.shares); break;
            case 'D': ok = remove(e.ref); break;
            case 'U': {
                const std::uint32_t oi = lookup(e.ref);
                if (oi == kNil) { ok = false; break; }
                const std::uint16_t loc = orders_[oi].locate;
                const std::uint8_t side = orders_[oi].side;
                remove(e.ref);
                ok = add(e.new_ref, loc, side, e.price, e.shares);
                break;
            }
            default: ok = false;
        }
        ++applied_;
        if (!ok) ++errors_;
        return ok;
    }

    // Pre-size the level arrays of one stock (call it on the Stock Directory
    // message, or for every locate before the open, to keep even the first
    // add of a stock allocation-free). More than kLevelsPerSide levels on one
    // side still works: the array grows (one amortised reallocation).
    void prepare(std::uint16_t loc) {
        books_[loc].side[0].reserve(kLevelsPerSide);
        books_[loc].side[1].reserve(kLevelsPerSide);
    }

    // ---- read side (tests, fingerprints) ----
    std::uint64_t applied() const { return applied_; }
    std::uint64_t errors() const { return errors_; }
    std::size_t total_orders() const { return live_; }
    std::size_t peak_orders() const { return peak_; }   // max live orders seen
    std::size_t order_count(std::uint16_t loc) const { return books_[loc].orders; }
    // Best price in ITCH 1/10000 $, 0 if that side is empty.
    std::uint32_t best_bid(std::uint16_t loc) const { return best(loc, 0); }
    std::uint32_t best_ask(std::uint16_t loc) const { return best(loc, 1); }
    std::uint64_t side_shares(std::uint16_t loc, int side) const {
        std::uint64_t s = 0;
        for (const LevelRef& r : books_[loc].side[side]) s += levels_[r.level].shares;
        return s;
    }
    std::size_t level_count(std::uint16_t loc, int side) const { return books_[loc].side[side].size(); }
    // (ref, shares) queued at one price, front first.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> queue_at(std::uint16_t loc, int side,
                                                                  std::uint32_t price) const {
        std::vector<std::pair<std::uint64_t, std::uint32_t>> out;
        for (const LevelRef& r : books_[loc].side[side])
            if (r.price == price)
                for (std::uint32_t i = levels_[r.level].head; i != kNil; i = orders_[i].next)
                    out.emplace_back(orders_[i].ref, orders_[i].shares);
        return out;
    }
    // Shares of a live order, -1 if unknown.
    long long shares_of(std::uint64_t ref) const {
        const std::uint32_t oi = lookup(ref);
        return oi == kNil ? -1 : static_cast<long long>(orders_[oi].shares);
    }

private:
    static constexpr std::size_t kLevelsPerSide = 256;

    struct OrderNode {                 // 32 bytes, two per 64-byte line
        std::uint64_t ref;
        std::uint32_t shares;
        std::uint32_t level;           // index into levels_
        std::uint32_t prev, next;      // FIFO links (next doubles as free-list link)
        std::uint16_t locate;
        std::uint8_t side;             // 0 bid, 1 ask
        std::uint8_t pad_[5];
    };
    static_assert(sizeof(OrderNode) == 32, "OrderNode layout");
    struct Level {
        std::uint64_t shares;          // total resting at this price
        std::uint32_t price, count;
        std::uint32_t head, tail;      // FIFO (head = front of queue)
        std::uint32_t next;            // free-list link
        std::uint32_t pad_;
    };
    struct LevelRef { std::uint32_t price, level; };
    // side[0] bids ascending, side[1] asks descending: best price is back().
    struct Book { std::vector<LevelRef> side[2]; std::uint32_t orders = 0; };
    struct Slot { std::uint64_t ref; std::uint32_t idx; };

    std::vector<OrderNode> orders_;
    std::vector<Level> levels_;
    std::vector<Book> books_;
    std::vector<Slot> table_;
    std::uint64_t mask_ = 0;
    int shift_ = 64;
    std::uint32_t free_order_ = kNil, free_level_ = kNil;
    std::size_t live_ = 0, peak_ = 0;
    std::uint64_t applied_ = 0, errors_ = 0;

    // Fibonacci hashing: ITCH refs are sequential, the multiply spreads them.
    std::uint64_t home(std::uint64_t ref) const { return (ref * 0x9E3779B97F4A7C15ull) >> shift_; }

    std::uint32_t lookup(std::uint64_t ref) const {
        for (std::uint64_t i = home(ref);; i = (i + 1) & mask_) {
            const Slot& s = table_[i];
            if (s.idx == kNil) return kNil;
            if (s.ref == ref) return s.idx;
        }
    }
    bool insert_ref(std::uint64_t ref, std::uint32_t idx) {
        for (std::uint64_t i = home(ref);; i = (i + 1) & mask_) {
            Slot& s = table_[i];
            if (s.idx == kNil) { s = Slot{ref, idx}; return true; }
            if (s.ref == ref) return false;               // duplicate live ref
        }
    }
    void erase_ref(std::uint64_t ref) {
        std::uint64_t i = home(ref);
        while (table_[i].ref != ref || table_[i].idx == kNil) i = (i + 1) & mask_;
        // Backward-shift deletion keeps every probe chain intact without tombstones.
        for (std::uint64_t j = (i + 1) & mask_;; j = (j + 1) & mask_) {
            if (table_[j].idx == kNil) break;
            const std::uint64_t h = home(table_[j].ref);
            // move j into hole i if its home is not in the cyclic range (i, j]
            if (((j - h) & mask_) >= ((j - i) & mask_)) { table_[i] = table_[j]; i = j; }
        }
        table_[i].idx = kNil;
    }

    std::uint32_t best(std::uint16_t loc, int side) const {
        const auto& v = books_[loc].side[side];
        return v.empty() ? 0 : v.back().price;
    }

    // Position of `price` in a side array, scanning from the best end.
    // better(a, b): a is a better price than b on this side.
    static bool better(int side, std::uint32_t a, std::uint32_t b) { return side == 0 ? a > b : a < b; }

    bool add(std::uint64_t ref, std::uint16_t loc, std::uint8_t side, std::uint32_t price, std::uint32_t shares) {
        if (shares == 0 || free_order_ == kNil) return false;
        const std::uint32_t oi = free_order_;
        if (!insert_ref(ref, oi)) return false;
        free_order_ = orders_[oi].next;

        Book& b = books_[loc];
        if (b.side[0].capacity() == 0) prepare(loc);       // once per stock
        auto& v = b.side[side];
        // Walk from the best end while the existing price is better than ours.
        std::size_t pos = v.size();
        while (pos > 0 && better(side, v[pos - 1].price, price)) --pos;
        std::uint32_t li;
        if (pos > 0 && v[pos - 1].price == price) {
            li = v[pos - 1].level;
        } else {
            if (free_level_ == kNil) { erase_ref(ref); orders_[oi].next = free_order_; free_order_ = oi; return false; }
            li = free_level_;
            free_level_ = levels_[li].next;
            levels_[li] = Level{0, price, 0, kNil, kNil, kNil, 0};
            v.insert(v.begin() + static_cast<std::ptrdiff_t>(pos), LevelRef{price, li});
        }
        Level& L = levels_[li];
        OrderNode& o = orders_[oi];
        o.ref = ref; o.shares = shares; o.level = li; o.locate = loc; o.side = side;
        o.prev = L.tail; o.next = kNil;
        if (L.tail != kNil) orders_[L.tail].next = oi; else L.head = oi;
        L.tail = oi;
        L.shares += shares;
        ++L.count;
        ++b.orders;
        if (++live_ > peak_) peak_ = live_;
        return true;
    }

    bool reduce(std::uint64_t ref, std::uint32_t qty) {
        const std::uint32_t oi = lookup(ref);
        if (oi == kNil) return false;
        OrderNode& o = orders_[oi];
        if (qty > o.shares) return false;
        if (qty == o.shares) return remove(ref);
        o.shares -= qty;
        levels_[o.level].shares -= qty;
        return true;
    }

    bool remove(std::uint64_t ref) {
        const std::uint32_t oi = lookup(ref);
        if (oi == kNil) return false;
        OrderNode& o = orders_[oi];
        const std::uint32_t li = o.level;
        Level& L = levels_[li];
        if (o.prev != kNil) orders_[o.prev].next = o.next; else L.head = o.next;
        if (o.next != kNil) orders_[o.next].prev = o.prev; else L.tail = o.prev;
        L.shares -= o.shares;
        Book& b = books_[o.locate];
        if (--L.count == 0) {
            auto& v = b.side[o.side];
            std::size_t pos = v.size();
            while (v[pos - 1].level != li) --pos;            // near the back in practice
            v.erase(v.begin() + static_cast<std::ptrdiff_t>(pos - 1));
            L.next = free_level_;
            free_level_ = li;
        }
        --b.orders;
        --live_;
        erase_ref(ref);
        o.next = free_order_;
        free_order_ = oi;
        return true;
    }
};

} // namespace orderbook

#endif // FAST_BOOK_HPP
