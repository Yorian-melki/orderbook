#ifndef MATCHING_ENGINE_HPP
#define MATCHING_ENGINE_HPP

#include "order_book.hpp"
#include <algorithm>
#include <cmath>
#include <vector>

namespace orderbook {

// Represents a completed trade
struct Trade {
    uint64_t buy_order_id;
    uint64_t sell_order_id;
    double price;
    uint32_t quantity;
};

// Why an incoming order was refused. A refused order produces no trade and
// leaves the book unchanged.
enum class RejectReason {
    None,
    DuplicateId,   // an order with the same ID is currently resting in the book
    ZeroQuantity,  // quantity == 0
    InvalidPrice   // limit order whose price is not a finite number > 0
};

// Result of processing one incoming order.
struct ExecutionReport {
    bool accepted = true;
    RejectReason reason = RejectReason::None;
    std::vector<Trade> trades;  // in execution order
    uint32_t rested_quantity = 0; // limit remainder placed on the book
};

class MatchingEngine {
public:
    // Process an incoming order.
    // Validation happens BEFORE any matching, so a refused order never trades.
    // Cost of an accepted order: O(F) for F fills (each fill is O(1) average:
    // best level is begin(), the filled order is removed through the hash
    // index) plus O(log L) if a limit remainder is placed on the book.
    ExecutionReport process_order(Order order) {
        ExecutionReport report;
        if (order.quantity == 0) {
            return reject(report, RejectReason::ZeroQuantity);
        }
        if (order.type == OrderType::Limit &&
            !(std::isfinite(order.price) && order.price > 0.0)) {
            return reject(report, RejectReason::InvalidPrice);
        }
        if (book_.contains(order.id)) {
            return reject(report, RejectReason::DuplicateId);
        }

        order.timestamp = std::chrono::steady_clock::now();

        if (order.side == Side::Buy) {
            match(order, report.trades,
                  [&] { return book_.best_ask_price(); },
                  [&] { return book_.get_best_ask(); },
                  [](double limit, double best) { return limit >= best; });
        } else {
            match(order, report.trades,
                  [&] { return book_.best_bid_price(); },
                  [&] { return book_.get_best_bid(); },
                  [](double limit, double best) { return limit <= best; });
        }

        // Limit: the remainder rests on the book. Market: the remainder is
        // dropped (immediate-or-cancel behaviour, never placed on the book).
        if (order.type == OrderType::Limit && order.quantity > 0) {
            book_.add_order(order); // cannot fail: ID checked above, and
                                    // matching never adds IDs to the book
            report.rested_quantity = order.quantity;
        }
        return report;
    }

    // Cancel an existing order. O(1) average.
    bool cancel_order(uint64_t order_id) {
        return book_.cancel_order(order_id);
    }

    // Access to book state (for testing/display)
    const OrderBook& book() const { return book_; }

    bool has_bids() const { return book_.has_bids(); }
    bool has_asks() const { return book_.has_asks(); }
    std::optional<double> best_bid() const { return book_.best_bid_price(); }
    std::optional<double> best_ask() const { return book_.best_ask_price(); }

private:
    OrderBook book_;

    static ExecutionReport& reject(ExecutionReport& r, RejectReason why) {
        r.accepted = false;
        r.reason = why;
        return r;
    }

    // Match against the opposite side while the order has quantity, the
    // opposite side is not empty, and (for a limit order) the price crosses.
    template <typename BestPrice, typename BestOrder, typename Crosses>
    void match(Order& incoming, std::vector<Trade>& trades,
               BestPrice best_price, BestOrder best_order, Crosses crosses) {
        while (incoming.quantity > 0) {
            std::optional<double> best = best_price();
            if (!best) break; // opposite side empty
            if (incoming.type == OrderType::Limit && !crosses(incoming.price, *best)) {
                break;
            }
            Order& resting = best_order()->get();
            trades.push_back(execute_trade(incoming, resting));
        }
    }

    // Execute a trade between the incoming order and the best resting order.
    // The trade happens at the resting order's price.
    Trade execute_trade(Order& incoming, Order& resting) {
        uint32_t fill_qty = std::min(incoming.quantity, resting.quantity);

        Trade trade;
        if (incoming.side == Side::Buy) {
            trade.buy_order_id = incoming.id;
            trade.sell_order_id = resting.id;
        } else {
            trade.buy_order_id = resting.id;
            trade.sell_order_id = incoming.id;
        }
        trade.price = resting.price;
        trade.quantity = fill_qty;

        incoming.quantity -= fill_qty;
        resting.quantity -= fill_qty; // in place: keeps its queue position

        if (resting.quantity == 0) {
            book_.cancel_order(resting.id); // O(1) average removal
        }
        return trade;
    }
};

} // namespace orderbook

#endif // MATCHING_ENGINE_HPP
