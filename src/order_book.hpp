#ifndef ORDER_BOOK_HPP
#define ORDER_BOOK_HPP

#include "order.hpp"
#include <map>
#include <list>
#include <unordered_map>
#include <optional>
#include <functional>
#include <iterator>
#include <type_traits>
#include <utility>
#include <vector>

namespace orderbook {

// A price level contains a queue of orders (FIFO: push_back on arrival, serve front()).
using OrderQueue = std::list<Order>;

// Bids sorted highest price first, asks lowest price first, so that the best
// price on either side is always begin(), which is O(1) (the tree caches it).
using BidLevels = std::map<double, OrderQueue, std::greater<double>>;
using AskLevels = std::map<double, OrderQueue, std::less<double>>;

class OrderBook {
public:
    // Add a limit order to the book (no matching here: the engine matches first).
    // Returns false if the order is not a limit order, has zero quantity, or its
    // ID is already resting in the book.
    // Cost: O(log L) to find or create the price level (L = levels on that side),
    //       O(1) list append, O(1) average hash insert (amortised: rehashing).
    bool add_order(const Order& order) {
        if (order.type != OrderType::Limit || order.quantity == 0) {
            return false;
        }
        if (order_locations_.count(order.id)) {
            return false; // Duplicate ID
        }
        if (order.side == Side::Buy) {
            insert_into(bids_, order);
        } else {
            insert_into(asks_, order);
        }
        return true;
    }

    // Cancel an order by ID. Returns true if cancelled, false if not found.
    // Cost: O(1) average. One hash lookup returns the stored map iterator (the
    // price level) and list iterator (the order): no search in the price map.
    // Erasing an emptied level by iterator is amortised O(1) (C++ standard).
    // Worst case O(n) only if many IDs collide in the hash table.
    bool cancel_order(uint64_t order_id) {
        auto loc_it = order_locations_.find(order_id);
        if (loc_it == order_locations_.end()) {
            return false;
        }
        const OrderLocation& loc = loc_it->second;
        if (loc.side == Side::Buy) {
            erase_from(bids_, loc.bid_level, loc.order);
        } else {
            erase_from(asks_, loc.ask_level, loc.order);
        }
        order_locations_.erase(loc_it);
        return true;
    }

    // Remove `qty` shares from a resting order, keeping its queue position
    // (market-data partial cancel / partial execution). If the order reaches
    // zero shares it is removed. Returns false if the ID is unknown or qty
    // exceeds the remaining shares (book unchanged). O(1) average.
    bool reduce_order(uint64_t order_id, uint32_t qty) {
        auto loc_it = order_locations_.find(order_id);
        if (loc_it == order_locations_.end()) return false;
        Order& o = *loc_it->second.order;
        if (qty > o.quantity) return false;
        if (qty == o.quantity) return cancel_order(order_id);
        o.quantity -= qty;
        return true;
    }

    // Read-only access to a resting order, nullptr if absent. O(1) average.
    const Order* find(uint64_t order_id) const {
        auto it = order_locations_.find(order_id);
        return it == order_locations_.end() ? nullptr : &*it->second.order;
    }

    // True if an order with this ID is currently resting in the book. O(1) average.
    bool contains(uint64_t order_id) const {
        return order_locations_.count(order_id) != 0;
    }

    // Best resting order on each side (front of the best level). O(1).
    std::optional<std::reference_wrapper<Order>> get_best_bid() {
        if (bids_.empty()) return std::nullopt;
        return bids_.begin()->second.front();
    }
    std::optional<std::reference_wrapper<Order>> get_best_ask() {
        if (asks_.empty()) return std::nullopt;
        return asks_.begin()->second.front();
    }

    bool has_bids() const { return !bids_.empty(); }
    bool has_asks() const { return !asks_.empty(); }

    // Best prices. O(1).
    std::optional<double> best_bid_price() const {
        if (bids_.empty()) return std::nullopt;
        return bids_.begin()->first;
    }
    std::optional<double> best_ask_price() const {
        if (asks_.empty()) return std::nullopt;
        return asks_.begin()->first;
    }

    // Number of resting orders in the whole book. O(1).
    size_t order_count() const { return order_locations_.size(); }

    // Number of price levels on each side. O(1).
    size_t bid_level_count() const { return bids_.size(); }
    size_t ask_level_count() const { return asks_.size(); }

    // Inspection helper for tests: total resting quantity on one side. O(n).
    uint64_t side_quantity(Side side) const {
        uint64_t total = 0;
        auto sum = [&](const auto& levels) {
            for (const auto& lvl : levels)
                for (const Order& o : lvl.second) total += o.quantity;
        };
        if (side == Side::Buy) sum(bids_); else sum(asks_);
        return total;
    }

    // Inspection helper for tests: (ID, quantity) of the orders queued at one
    // price, in queue order. O(log L + k). Empty if the level does not exist.
    std::vector<std::pair<uint64_t, uint32_t>> queue_at(Side side, double price) const {
        std::vector<std::pair<uint64_t, uint32_t>> out;
        const OrderQueue* q = nullptr;
        if (side == Side::Buy) {
            auto it = bids_.find(price);
            if (it != bids_.end()) q = &it->second;
        } else {
            auto it = asks_.find(price);
            if (it != asks_.end()) q = &it->second;
        }
        if (q) {
            for (const Order& o : *q) out.emplace_back(o.id, o.quantity);
        }
        return out;
    }

private:
    BidLevels bids_;
    AskLevels asks_;

    // Where a resting order lives: its price level (map iterator) and its node
    // in that level's queue (list iterator). Both stay valid until that element
    // itself is erased (iterator stability of std::map and std::list).
    struct OrderLocation {
        Side side;
        BidLevels::iterator bid_level; // meaningful only if side == Buy
        AskLevels::iterator ask_level; // meaningful only if side == Sell
        OrderQueue::iterator order;
    };
    std::unordered_map<uint64_t, OrderLocation> order_locations_;

    template <typename Levels>
    void insert_into(Levels& levels, const Order& order) {
        auto level = levels.try_emplace(order.price).first; // O(log L)
        OrderQueue& queue = level->second;
        queue.push_back(order);                              // O(1)
        OrderLocation loc{};
        loc.side = order.side;
        if constexpr (std::is_same_v<Levels, BidLevels>) {
            loc.bid_level = level;
        } else {
            loc.ask_level = level;
        }
        loc.order = std::prev(queue.end());
        order_locations_.emplace(order.id, loc);             // O(1) average
    }

    template <typename Levels>
    static void erase_from(Levels& levels, typename Levels::iterator level,
                           OrderQueue::iterator order) {
        level->second.erase(order);  // O(1)
        if (level->second.empty()) {
            levels.erase(level);     // amortised O(1), no search
        }
    }
};

} // namespace orderbook

#endif // ORDER_BOOK_HPP
