// Correctness tests for the matching engine. Plain asserts, no framework.
#include <cstdio>
#include <cstdlib>

#include "lob/order_book.hpp"

using namespace lob;

static int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

using Book = OrderBook<PoolAllocator>;

static Book make_book() { return Book(1, 10'000, 1024, 1024); }

static void test_best_quotes() {
    Book b = make_book();
    CHECK(b.best_bid() == kNoPrice);
    CHECK(b.best_ask() == kNoPrice);
    b.add_limit(Side::Buy, 100, 10);
    b.add_limit(Side::Buy, 102, 5);
    b.add_limit(Side::Sell, 110, 7);
    b.add_limit(Side::Sell, 108, 3);
    CHECK(b.best_bid() == 102);
    CHECK(b.best_ask() == 108);
    CHECK(b.qty_at(Side::Buy, 100) == 10);
    CHECK(b.open_orders() == 4);
}

static void test_cross_trades_at_maker_price() {
    Book b = make_book();
    b.add_limit(Side::Sell, 100, 10);
    OrderId taker = b.add_limit(Side::Buy, 105, 4);  // willing to pay 105
    CHECK(b.trades().size() == 1);
    CHECK(b.trades()[0].price == 100);  // price improvement: fills at 100
    CHECK(b.trades()[0].qty == 4);
    CHECK(b.trades()[0].taker_id == taker);
    CHECK(b.qty_at(Side::Sell, 100) == 6);  // partial fill leaves 6 resting
    CHECK(b.best_bid() == kNoPrice);        // taker fully filled, nothing rests
}

static void test_fifo_within_level() {
    Book b = make_book();
    OrderId first = b.add_limit(Side::Sell, 100, 5);
    OrderId second = b.add_limit(Side::Sell, 100, 5);
    b.add_limit(Side::Buy, 100, 7);
    CHECK(b.trades().size() == 2);
    CHECK(b.trades()[0].maker_id == first);   // time priority: oldest fills first
    CHECK(b.trades()[0].qty == 5);
    CHECK(b.trades()[1].maker_id == second);
    CHECK(b.trades()[1].qty == 2);
    CHECK(b.find(first) == nullptr);          // fully filled -> gone
    CHECK(b.find(second)->qty == 3);
}

static void test_remainder_rests() {
    Book b = make_book();
    b.add_limit(Side::Sell, 100, 5);
    OrderId id = b.add_limit(Side::Buy, 101, 12);  // takes 5, rests 7 at 101
    CHECK(b.best_ask() == kNoPrice);
    CHECK(b.best_bid() == 101);
    CHECK(b.find(id)->qty == 7);
}

static void test_market_sweeps_levels() {
    Book b = make_book();
    b.add_limit(Side::Sell, 100, 5);
    b.add_limit(Side::Sell, 101, 5);
    b.add_limit(Side::Sell, 103, 5);
    Qty filled = b.add_market(Side::Buy, 12);
    CHECK(filled == 12);
    CHECK(b.trades().size() == 3);
    CHECK(b.trades()[2].price == 103);
    CHECK(b.best_ask() == 103);              // 5+5+2 filled, 3 left on the last level
    CHECK(b.qty_at(Side::Sell, 103) == 3);
}

static void test_market_ioc_remainder_dies() {
    Book b = make_book();
    CHECK(b.add_market(Side::Sell, 10) == 0);  // empty book: nothing fills
    b.add_limit(Side::Buy, 100, 4);
    CHECK(b.add_market(Side::Sell, 10) == 4);  // fills 4, remainder discarded
    CHECK(b.best_bid() == kNoPrice);
    CHECK(b.open_orders() == 0);
}

static void test_cancel() {
    Book b = make_book();
    OrderId a = b.add_limit(Side::Buy, 100, 10);
    OrderId c = b.add_limit(Side::Buy, 100, 10);
    CHECK(b.cancel(a));
    CHECK(!b.cancel(a));                       // double cancel fails
    CHECK(!b.cancel(999'999));                 // unknown id fails
    CHECK(b.qty_at(Side::Buy, 100) == 10);
    b.add_limit(Side::Sell, 100, 5);
    CHECK(b.trades()[0].maker_id == c);        // canceled order never trades
    b.clear_trades();
    // cancel the last order at a level clears the level and best bid
    CHECK(b.cancel(c));
    CHECK(b.best_bid() == kNoPrice);
}

static void test_best_updates_when_level_empties() {
    Book b = make_book();
    b.add_limit(Side::Buy, 100, 5);
    b.add_limit(Side::Buy, 98, 5);
    b.add_limit(Side::Sell, 100, 5);           // wipes out the 100 level
    CHECK(b.best_bid() == 98);
}

static void test_modify_qty_decrease_keeps_priority() {
    Book b = make_book();
    OrderId first = b.add_limit(Side::Sell, 100, 10);
    b.add_limit(Side::Sell, 100, 10);
    CHECK(b.modify(first, 100, 4));            // shrink in place
    CHECK(b.qty_at(Side::Sell, 100) == 14);
    b.add_limit(Side::Buy, 100, 4);
    CHECK(b.trades()[0].maker_id == first);    // still first in the queue
}

static void test_modify_qty_increase_loses_priority() {
    Book b = make_book();
    OrderId first = b.add_limit(Side::Sell, 100, 5);
    OrderId second = b.add_limit(Side::Sell, 100, 5);
    CHECK(b.modify(first, 100, 8));            // increase -> goes to the back
    b.add_limit(Side::Buy, 100, 5);
    CHECK(b.trades()[0].maker_id == second);
    CHECK(b.find(first)->qty == 8);
}

static void test_modify_price_moves_and_can_execute() {
    Book b = make_book();
    OrderId id = b.add_limit(Side::Buy, 100, 5);
    CHECK(b.modify(id, 99, 5));                // reprice down
    CHECK(b.best_bid() == 99);
    b.add_limit(Side::Sell, 101, 5);
    CHECK(b.modify(id, 101, 5));               // reprice up into the ask: trades
    CHECK(b.trades().size() == 1);
    CHECK(b.trades()[0].price == 101);
    CHECK(b.find(id) == nullptr);              // fully filled by the modify
    CHECK(!b.modify(id, 100, 5));              // dead order can't be modified
}

static void test_rejects() {
    Book b = make_book();
    CHECK(b.add_limit(Side::Buy, 0, 10) == kInvalidOrderId);        // below band
    CHECK(b.add_limit(Side::Buy, 20'000, 10) == kInvalidOrderId);   // above band
    CHECK(b.add_limit(Side::Buy, 100, 0) == kInvalidOrderId);       // zero qty
    OrderId id = b.add_limit(Side::Buy, 100, 5);
    CHECK(!b.modify(id, 100, 0));                                   // zero qty modify
    CHECK(!b.modify(id, 20'000, 5));                                // out of band
    CHECK(b.find(id)->qty == 5);                                    // untouched
}

static void test_heap_allocator_variant() {
    OrderBook<HeapAllocator> b(1, 1'000, 16);
    b.add_limit(Side::Sell, 100, 5);
    b.add_limit(Side::Buy, 100, 5);
    CHECK(b.trades().size() == 1);
    CHECK(b.open_orders() == 0);
}

static void test_extreme_prices() {
    for (auto low : {Price{42}, kNoPrice}) {
        bool rejected = false;
        try { OrderBook<> invalid(low, 10, 4, 4); }
        catch (const std::invalid_argument&) { rejected = true; }
        CHECK(rejected);
    }
    OrderBook<HeapAllocator> b(-10, 100, 4);
    auto id = b.add_limit(Side::Buy, 5, 10);
    CHECK(!b.modify(id, INT64_MAX, 10));
    CHECK(b.add_limit(Side::Sell, INT64_MIN, 2) == kInvalidOrderId);
    CHECK(b.qty_at(Side::Buy, INT64_MAX) == 0);
    CHECK(b.qty_at(Side::Buy, 5) == 10);
    // Leave both sides occupied for the leak sanitizer.
    b.add_limit(Side::Sell, 6, 3);
}

int main() {
    test_extreme_prices();
    test_best_quotes();
    test_cross_trades_at_maker_price();
    test_fifo_within_level();
    test_remainder_rests();
    test_market_sweeps_levels();
    test_market_ioc_remainder_dies();
    test_cancel();
    test_best_updates_when_level_empties();
    test_modify_qty_decrease_keeps_priority();
    test_modify_qty_increase_loses_priority();
    test_modify_price_moves_and_can_execute();
    test_rejects();
    test_heap_allocator_variant();
    if (g_failures == 0) {
        std::printf("all tests passed\n");
        return 0;
    }
    std::fprintf(stderr, "%d check(s) failed\n", g_failures);
    return 1;
}
