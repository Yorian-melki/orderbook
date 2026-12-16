#ifndef FEED_HPP
#define FEED_HPP

// Market-data feed handler: ITCH messages -> compact BookEvent -> per-stock
// OrderBook.
//
// Threading model (see feed_handler.cpp):
//   producer thread : parse_stream() + EventBuilder  -> SPSCQueue<BookEvent>
//   consumer thread : SPSCQueue<BookEvent>           -> BookManager::apply()
// BookEvent is a 48-byte POD, so a queue slot is a plain copy and 128-byte
// cache line carries 2.67 events.

#include "itch.hpp"
#include "order_book.hpp"
#include <cstdint>
#include <memory>
#include <vector>

namespace orderbook {

struct BookEvent {
    std::uint64_t ref;       // order reference (orig ref for Replace)
    std::uint64_t new_ref;   // Replace only
    std::uint64_t itch_ts;   // ITCH timestamp, ns since midnight
    std::uint64_t t_enqueue; // tsc::now() when the producer queued it (0 = not timed)
    std::uint32_t shares;
    std::uint32_t price;     // 1/10000 dollars
    std::uint16_t locate;
    char type;               // 'A' add, 'E' execute, 'X' cancel, 'D' delete, 'U' replace
    char side;               // 'B' / 'S' for adds
    std::uint32_t pad_ = 0;
};
static_assert(sizeof(BookEvent) == 48, "BookEvent layout");

// ITCH handler: turns book-relevant messages into BookEvents and passes them
// to `sink(const BookEvent&)`. Non-book messages are counted only.
template <typename Sink>
struct EventBuilder : itch::NullHandler {
    Sink& sink;
    std::uint64_t events = 0, ignored = 0;
    explicit EventBuilder(Sink& s) : sink(s) {}

    void emit(char type, const itch::Header& h, std::uint64_t ref, std::uint64_t new_ref,
              std::uint32_t shares, std::uint32_t price, char side) {
        BookEvent e{ref, new_ref, h.timestamp, 0, shares, price, h.locate, type, side, 0};
        sink(e);
        ++events;
    }
    void on_add(const itch::AddOrder& m) { emit('A', m.h, m.ref, 0, m.shares, m.price, m.side); }
    void on_executed(const itch::OrderExecuted& m) { emit('E', m.h, m.ref, 0, m.shares, 0, 0); }
    void on_cancel(const itch::OrderCancel& m) { emit('X', m.h, m.ref, 0, m.shares, 0, 0); }
    void on_delete(const itch::OrderDelete& m) { emit('D', m.h, m.ref, 0, 0, 0, 0); }
    void on_replace(const itch::OrderReplace& m) { emit('U', m.h, m.orig_ref, m.new_ref, m.shares, m.price, 0); }
    void on_system_event(const itch::SystemEvent&) { ++ignored; }
    void on_stock_directory(const itch::StockDirectory&) { ++ignored; }
    void on_trade(const itch::Trade&) { ++ignored; }  // non-displayed: no book change
    void on_other(const itch::Header&) { ++ignored; }
};

// One OrderBook per stock locate (ITCH locates are 1..65535, dense per day).
class BookManager {
public:
    BookManager() : books_(65536) {}

    // Apply one event. Returns false if it referenced an unknown order or
    // asked for more shares than rest (counted in errors()).
    bool apply(const BookEvent& e) {
        OrderBook& b = book(e.locate);
        bool ok = true;
        switch (e.type) {
            case 'A': ok = b.add_order(make(e.ref, e.side == 'B' ? Side::Buy : Side::Sell, e.price, e.shares)); break;
            case 'E':
            case 'X': ok = b.reduce_order(e.ref, e.shares); break;
            case 'D': ok = b.cancel_order(e.ref); break;
            case 'U': {
                // Replace = delete original + add new reference, same side,
                // new price/size, loses time priority (ITCH 5.0 semantics).
                const Order* o = b.find(e.ref);
                if (!o) { ok = false; break; }
                const Side side = o->side;
                b.cancel_order(e.ref);
                ok = b.add_order(make(e.new_ref, side, e.price, e.shares));
                break;
            }
            default: ok = false;
        }
        ++applied_;
        if (!ok) ++errors_;
        return ok;
    }

    OrderBook* get(std::uint16_t locate) const { return books_[locate].get(); }
    std::uint64_t applied() const { return applied_; }
    std::uint64_t errors() const { return errors_; }
    std::size_t total_orders() const {
        std::size_t n = 0;
        for (auto& b : books_) if (b) n += b->order_count();
        return n;
    }

private:
    std::vector<std::unique_ptr<OrderBook>> books_;
    std::uint64_t applied_ = 0, errors_ = 0;

    OrderBook& book(std::uint16_t locate) {
        auto& p = books_[locate];
        if (!p) p = std::make_unique<OrderBook>();
        return *p;
    }
    static Order make(std::uint64_t id, Side side, std::uint32_t price, std::uint32_t shares) {
        Order o{};
        o.id = id;
        o.type = OrderType::Limit;
        o.side = side;
        o.price = price / 10000.0;  // same integer -> same double, so level keys are stable
        o.quantity = shares;
        return o;
    }
};

} // namespace orderbook

#endif // FEED_HPP
