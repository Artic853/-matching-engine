#pragma once
// Low-latency limit order book with price-time priority matching.
//
// Design notes:
//  - Price levels live in a dense array indexed by tick (one per side), not a
//    sorted container. Lookup by price is a single array index.
//  - Each level is an intrusive doubly-linked FIFO of orders, so time priority
//    is the list order and cancel is an O(1) unlink.
//  - A per-side bitmap (one bit per tick) finds the next non-empty level after
//    a level empties using hardware bit scans instead of walking ticks.
//  - Orders are allocated from a chunked object pool (see PoolAllocator); the
//    pool never moves live orders, so raw pointers stay valid.
//  - Order IDs are assigned sequentially by the engine, so the ID -> order
//    lookup used by cancel/modify is a flat vector, not a hash map.

#include <bit>
#include <cassert>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <limits>
#include <vector>

namespace lob {

using Price = std::int64_t;   // integer ticks
using Qty = std::uint64_t;
using OrderId = std::uint64_t;

inline constexpr Price kNoPrice = INT64_MIN;
inline constexpr OrderId kInvalidOrderId = 0;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

struct Trade {
    OrderId taker_id;
    OrderId maker_id;
    Price price;  // always the maker's (resting) price
    Qty qty;
};

// Intrusive list node. 48 bytes; pool chunks keep arrival-order locality.
struct Order {
    OrderId id;
    Qty qty;      // remaining quantity
    Price price;
    Order* prev;
    Order* next;
    Side side;
};

// Chunked pool: frees go on a free list, chunks are never released or moved,
// so Order* handles held by the book remain stable. Growth allocates a new
// chunk; it never copies existing orders.
class PoolAllocator {
public:
    explicit PoolAllocator(std::size_t initial_capacity) {
        grow(initial_capacity ? initial_capacity : 1024);
    }

    Order* alloc() {
        if (!free_head_) grow(last_chunk_size_);
        Order* o = free_head_;
        free_head_ = o->next;
        return o;
    }

    void release(Order* o) {
        o->next = free_head_;
        free_head_ = o;
    }

private:
    void grow(std::size_t n) {
        chunks_.emplace_back(new Order[n]);
        Order* chunk = chunks_.back().get();
        for (std::size_t i = 0; i + 1 < n; ++i) chunk[i].next = &chunk[i + 1];
        chunk[n - 1].next = free_head_;
        free_head_ = chunk;
        last_chunk_size_ = n;
    }

    std::vector<std::unique_ptr<Order[]>> chunks_;
    Order* free_head_ = nullptr;
    std::size_t last_chunk_size_ = 0;
};

// Naive baseline used to measure what the pool buys us: one heap
// allocation/free per resting order.
class HeapAllocator {
public:
    explicit HeapAllocator(std::size_t /*initial_capacity*/) {}
    Order* alloc() { return new Order; }
    void release(Order* o) { delete o; }
};

struct PriceLevel {
    Order* head = nullptr;  // oldest (first to fill)
    Order* tail = nullptr;  // newest
    Qty total_qty = 0;
};

template <class Allocator = PoolAllocator>
class OrderBook {
public:
    // Accepts prices in [min_price, max_price] (inclusive), in ticks.
    // expected_total_orders sizes the id-lookup table (ids are never reused);
    // expected_open_orders sizes the allocator (peak simultaneously-resting
    // orders). Sizing both up front keeps reallocation out of the hot path.
    OrderBook(Price min_price, Price max_price, std::size_t expected_total_orders = 1 << 20,
              std::size_t expected_open_orders = 1 << 20)
        : min_price_(min_price),
          num_ticks_(checked_ticks(min_price, max_price)),
          num_words_(1 + (num_ticks_ - 1) / 64),
          alloc_(expected_open_orders) {
        bids_.resize(static_cast<std::size_t>(num_ticks_));
        asks_.resize(static_cast<std::size_t>(num_ticks_));
        bid_bits_.assign(static_cast<std::size_t>(num_words_), 0);
        ask_bits_.assign(static_cast<std::size_t>(num_words_), 0);
        index_.reserve(expected_total_orders + 1);
        index_.push_back(nullptr);  // id 0 is invalid
        trades_.reserve(1 << 16);
    }

    OrderBook(const OrderBook&) = delete;
    OrderBook& operator=(const OrderBook&) = delete;
    OrderBook(OrderBook&&) = delete;
    OrderBook& operator=(OrderBook&&) = delete;

    ~OrderBook() {
        // A heap-backed book may still contain resting orders at teardown.
        for (auto& level : bids_) drain(level);
        for (auto& level : asks_) drain(level);
    }

    // Submits a limit order. Matches immediately against the opposite side
    // while it crosses; any remainder rests at `price` behind existing orders
    // at that level (price-time priority). Returns the order id, or
    // kInvalidOrderId if the order was rejected (bad price/qty).
    OrderId add_limit(Side side, Price price, Qty qty) {
        std::int64_t idx = price_index(price);
        if (idx < 0 || idx >= num_ticks_ || qty == 0) return kInvalidOrderId;
        OrderId id = next_id_++;
        index_.push_back(nullptr);
        Qty remaining = match(side, idx, qty, id);
        if (remaining == 0) return id;
        Order* o = alloc_.alloc();
        o->id = id;
        o->qty = remaining;
        o->price = price;
        o->side = side;
        insert_resting(o, idx);
        index_[id] = o;
        return id;
    }

    // Market order: fills at successively worse prices until filled or the
    // opposite side is empty. Unfilled remainder is discarded (IOC).
    // Returns the filled quantity.
    Qty add_market(Side side, Qty qty) {
        if (qty == 0) return 0;
        OrderId id = next_id_++;
        index_.push_back(nullptr);
        std::int64_t worst = side == Side::Buy ? num_ticks_ - 1 : 0;
        return qty - match(side, worst, qty, id);
    }

    // O(1): unlink from its level, return to the pool.
    bool cancel(OrderId id) {
        if (id >= index_.size()) return false;
        Order* o = index_[id];
        if (!o) return false;
        unlink(o);
        index_[id] = nullptr;
        alloc_.release(o);
        return true;
    }

    // Exchange-style modify semantics:
    //  - quantity decrease at the same price: in place, keeps time priority
    //  - price change or quantity increase: loses priority (treated as a new
    //    arrival, and may trade immediately if the new price crosses)
    bool modify(OrderId id, Price new_price, Qty new_qty) {
        if (id >= index_.size() || new_qty == 0) return false;
        Order* o = index_[id];
        if (!o) return false;
        std::int64_t new_idx = price_index(new_price);
        if (new_idx < 0 || new_idx >= num_ticks_) return false;
        if (new_price == o->price && new_qty <= o->qty) {
            level(o->side, new_idx).total_qty -= o->qty - new_qty;
            o->qty = new_qty;
            return true;
        }
        unlink(o);
        Qty remaining = match(o->side, new_idx, new_qty, id);
        if (remaining == 0) {
            index_[id] = nullptr;
            alloc_.release(o);
            return true;
        }
        o->price = new_price;
        o->qty = remaining;
        insert_resting(o, new_idx);
        return true;
    }

    Price best_bid() const { return best_bid_ >= 0 ? min_price_ + best_bid_ : kNoPrice; }
    Price best_ask() const { return best_ask_ >= 0 ? min_price_ + best_ask_ : kNoPrice; }

    Qty qty_at(Side side, Price price) const {
        std::int64_t idx = price_index(price);
        if (idx < 0 || idx >= num_ticks_) return 0;
        const auto& levels = side == Side::Buy ? bids_ : asks_;
        return levels[static_cast<std::size_t>(idx)].total_qty;
    }

    const Order* find(OrderId id) const { return id < index_.size() ? index_[id] : nullptr; }

    std::size_t open_orders() const { return open_orders_; }

    const std::vector<Trade>& trades() const { return trades_; }
    void clear_trades() { trades_.clear(); }

private:
    static std::int64_t checked_ticks(Price low, Price high) {
        const auto span = static_cast<std::uint64_t>(high) - static_cast<std::uint64_t>(low);
        if (low == kNoPrice || low > high || span >= std::vector<PriceLevel>().max_size())
            throw std::invalid_argument("invalid tick range or reserved price");
        return static_cast<std::int64_t>(span + 1);
    }

    std::int64_t price_index(Price price) const {
        const auto offset = static_cast<std::uint64_t>(price) - static_cast<std::uint64_t>(min_price_);
        return offset < static_cast<std::uint64_t>(num_ticks_) ? static_cast<std::int64_t>(offset) : -1;
    }

    void drain(PriceLevel& level) {
        while (level.head) {
            Order* order = level.head;
            level.head = order->next;
            alloc_.release(order);
        }
    }

    PriceLevel& level(Side side, std::int64_t idx) {
        auto& levels = side == Side::Buy ? bids_ : asks_;
        return levels[static_cast<std::size_t>(idx)];
    }

    // Core matching loop. limit_idx is the worst price index the taker
    // accepts. Returns the unfilled quantity.
    Qty match(Side taker_side, std::int64_t limit_idx, Qty qty, OrderId taker_id) {
        if (taker_side == Side::Buy) {
            while (qty > 0 && best_ask_ >= 0 && best_ask_ <= limit_idx)
                qty = fill_level(best_ask_, Side::Sell, qty, taker_id);
        } else {
            while (qty > 0 && best_bid_ >= 0 && best_bid_ >= limit_idx)
                qty = fill_level(best_bid_, Side::Buy, qty, taker_id);
        }
        return qty;
    }

    // Fills against one price level in FIFO order. If the level empties, the
    // bitmap finds the next best level. Returns taker quantity still open.
    Qty fill_level(std::int64_t idx, Side maker_side, Qty qty, OrderId taker_id) {
        PriceLevel& lvl = level(maker_side, idx);
        Price px = min_price_ + idx;
        Order* maker = lvl.head;
        while (qty > 0 && maker) {
            Qty fill = maker->qty < qty ? maker->qty : qty;
            trades_.push_back(Trade{taker_id, maker->id, px, fill});
            qty -= fill;
            maker->qty -= fill;
            lvl.total_qty -= fill;
            if (maker->qty == 0) {
                Order* next = maker->next;
                index_[maker->id] = nullptr;
                alloc_.release(maker);
                --open_orders_;
                maker = next;
            }
        }
        lvl.head = maker;
        if (!maker) {
            lvl.tail = nullptr;
            if (maker_side == Side::Sell) {
                clear_bit(ask_bits_, idx);
                best_ask_ = find_ge(ask_bits_, idx + 1);
            } else {
                clear_bit(bid_bits_, idx);
                best_bid_ = find_le(bid_bits_, idx - 1);
            }
        } else {
            maker->prev = nullptr;
        }
        return qty;
    }

    void insert_resting(Order* o, std::int64_t idx) {
        PriceLevel& lvl = level(o->side, idx);
        o->next = nullptr;
        o->prev = lvl.tail;
        if (lvl.tail) {
            lvl.tail->next = o;
        } else {
            lvl.head = o;
            if (o->side == Side::Buy) {
                set_bit(bid_bits_, idx);
                if (idx > best_bid_) best_bid_ = idx;
            } else {
                set_bit(ask_bits_, idx);
                if (best_ask_ < 0 || idx < best_ask_) best_ask_ = idx;
            }
        }
        lvl.tail = o;
        lvl.total_qty += o->qty;
        ++open_orders_;
    }

    void unlink(Order* o) {
        std::int64_t idx = o->price - min_price_;
        PriceLevel& lvl = level(o->side, idx);
        if (o->prev) o->prev->next = o->next; else lvl.head = o->next;
        if (o->next) o->next->prev = o->prev; else lvl.tail = o->prev;
        lvl.total_qty -= o->qty;
        --open_orders_;
        if (!lvl.head) {
            if (o->side == Side::Buy) {
                clear_bit(bid_bits_, idx);
                if (idx == best_bid_) best_bid_ = find_le(bid_bits_, idx - 1);
            } else {
                clear_bit(ask_bits_, idx);
                if (idx == best_ask_) best_ask_ = find_ge(ask_bits_, idx + 1);
            }
        }
    }

    static void set_bit(std::vector<std::uint64_t>& bits, std::int64_t idx) {
        bits[static_cast<std::size_t>(idx >> 6)] |= 1ull << (idx & 63);
    }
    static void clear_bit(std::vector<std::uint64_t>& bits, std::int64_t idx) {
        bits[static_cast<std::size_t>(idx >> 6)] &= ~(1ull << (idx & 63));
    }

    // Highest set bit index <= start, or -1.
    std::int64_t find_le(const std::vector<std::uint64_t>& bits, std::int64_t start) const {
        if (start < 0) return -1;
        std::int64_t w = start >> 6;
        std::uint64_t word = bits[static_cast<std::size_t>(w)] & (~0ull >> (63 - (start & 63)));
        for (;;) {
            if (word) return (w << 6) + (63 - std::countl_zero(word));
            if (--w < 0) return -1;
            word = bits[static_cast<std::size_t>(w)];
        }
    }

    // Lowest set bit index >= start, or -1.
    std::int64_t find_ge(const std::vector<std::uint64_t>& bits, std::int64_t start) const {
        std::int64_t w = start >> 6;
        if (start < 0 || w >= num_words_) return -1;
        std::uint64_t word = bits[static_cast<std::size_t>(w)] & (~0ull << (start & 63));
        for (;;) {
            if (word) return (w << 6) + std::countr_zero(word);
            if (++w >= num_words_) return -1;
            word = bits[static_cast<std::size_t>(w)];
        }
    }

    Price min_price_;
    std::int64_t num_ticks_;
    std::int64_t num_words_;
    Allocator alloc_;

    std::vector<PriceLevel> bids_;
    std::vector<PriceLevel> asks_;
    std::vector<std::uint64_t> bid_bits_;
    std::vector<std::uint64_t> ask_bits_;
    std::int64_t best_bid_ = -1;  // tick index, -1 = empty side
    std::int64_t best_ask_ = -1;

    std::vector<Order*> index_;  // id -> live order (nullptr once dead)
    OrderId next_id_ = 1;
    std::size_t open_orders_ = 0;
    std::vector<Trade> trades_;
};

}  // namespace lob
