// Benchmark harness for the matching engine.
//
// Methodology:
//  - The order flow (op types, prices from a random-walk mid, quantities,
//    random picks) is generated up front so RNG cost is never measured.
//  - Each configuration gets two passes over the SAME deterministic flow with
//    a fresh book each time:
//      1. throughput pass: one wall-clock timer around the whole loop
//      2. latency pass: per-op __rdtsc() timestamps (converted to ns via a
//         calibration against steady_clock)
//    Splitting the passes keeps rdtsc overhead (~10-20ns) out of the
//    throughput number.
//  - Percentiles are computed per op type from the full sample set, not
//    averages: tail latency (p99/p99.9) is what matters in trading systems.
//  - Both allocator strategies (object pool vs new/delete per order) run in
//    the same binary for an apples-to-apples comparison.
//
// Measured latencies include a few nanoseconds of harness work (picking a
// cancel target from the live-order list); this is identical for both
// configurations.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include "lob/order_book.hpp"

using namespace lob;
using Clock = std::chrono::steady_clock;

static inline std::uint64_t rdtsc() { return __rdtsc(); }

// ---------------------------------------------------------------- op plan --

enum OpType : std::uint8_t { OP_ADD = 0, OP_CANCEL, OP_MODIFY, OP_MARKET, OP_TYPES };
static const char* kOpNames[OP_TYPES] = {"add", "cancel", "modify", "market"};

struct Op {
    std::int32_t price;   // absolute limit price (adds only)
    std::uint32_t pick;   // randomness for target selection / modify params
    std::uint16_t qty;
    std::uint8_t type;
    std::uint8_t side;    // 0 = buy, 1 = sell
};

struct Flow {
    std::vector<Op> ops;
    Price min_price, max_price;
};

// Mix: 50% adds around a random-walk mid (~13% of them cross the spread and
// trade on arrival), 32% cancels, 12% modifies, 6% market orders.
static Flow generate_flow(std::size_t n, std::uint64_t seed) {
    Flow f;
    f.min_price = 1;
    f.max_price = 200'000;
    std::int64_t mid = 100'000;
    std::mt19937_64 rng(seed);
    std::uniform_int_distribution<int> type_roll(0, 99);
    std::uniform_int_distribution<int> offset(-2, 12);   // <0 => crossing order
    std::uniform_int_distribution<int> qty(1, 200);
    f.ops.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        Op& op = f.ops[i];
        int roll = type_roll(rng);
        op.type = roll < 50 ? OP_ADD : roll < 82 ? OP_CANCEL : roll < 94 ? OP_MODIFY : OP_MARKET;
        op.side = static_cast<std::uint8_t>(rng() & 1);
        op.qty = static_cast<std::uint16_t>(qty(rng));
        op.pick = static_cast<std::uint32_t>(rng());
        int off = offset(rng);
        op.price = static_cast<std::int32_t>(op.side == 0 ? mid - off : mid + off);
        mid += (rng() & 1) ? 1 : -1;                     // random-walk mid
        if (mid < f.min_price + 1000) mid = f.min_price + 1000;
        if (mid > f.max_price - 1000) mid = f.max_price - 1000;
    }
    return f;
}

// ------------------------------------------------------------------ timer --

static double calibrate_cycles_per_ns() {
    auto t0 = Clock::now();
    std::uint64_t c0 = rdtsc();
    while (Clock::now() - t0 < std::chrono::milliseconds(300)) {
    }
    std::uint64_t c1 = rdtsc();
    auto t1 = Clock::now();
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
    return static_cast<double>(c1 - c0) / static_cast<double>(ns);
}

// ------------------------------------------------------------------- runs --

struct RunResult {
    double throughput_ops_sec = 0;
    std::uint64_t trades = 0;
    std::size_t peak_open = 0;
    // per-op-type cycle samples (latency pass only)
    std::vector<std::uint32_t> samples[OP_TYPES];
};

// Executes one op against the book. `live` tracks ids of orders we believe
// are resting so cancels/modifies target real orders. Some targets will have
// been filled in the meantime; those show up as (cheap) failed lookups,
// exactly as an exchange sees stale cancels.
template <class Book>
static inline std::uint8_t execute_op(Book& book, const Op& op, std::vector<OrderId>& live) {
    std::uint8_t type = op.type;
    // Guardrails keep the live set in a sane range regardless of fill rate.
    if (live.size() < 1'000) {
        if (type == OP_CANCEL || type == OP_MODIFY) type = OP_ADD;
    } else if (live.size() > 3'000'000 && type == OP_ADD) {
        type = OP_CANCEL;
    }
    switch (type) {
        case OP_ADD: {
            OrderId id = book.add_limit(op.side ? Side::Sell : Side::Buy, op.price, op.qty);
            live.push_back(id);
            break;
        }
        case OP_CANCEL: {
            std::size_t j = op.pick % live.size();
            OrderId id = live[j];
            live[j] = live.back();
            live.pop_back();
            book.cancel(id);
            break;
        }
        case OP_MODIFY: {
            std::size_t j = op.pick % live.size();
            const Order* o = book.find(live[j]);
            if (o) {
                Price np = o->price + static_cast<Price>((op.pick >> 8) % 5) - 2;
                book.modify(live[j], np, op.qty);
            } else {
                live[j] = live.back();  // stale id: drop it
                live.pop_back();
            }
            break;
        }
        default:
            book.add_market(op.side ? Side::Sell : Side::Buy, op.qty % 50 + 1);
            break;
    }
    return type;
}

template <class Alloc>
static RunResult run_config(const Flow& flow, std::size_t warmup, bool latency_pass) {
    // Pre-size the id table for every id the run will issue and the pool for
    // the observed peak of open orders (~69k for this flow, with headroom),
    // so neither reallocates/grows inside a measured op.
    OrderBook<Alloc> book(flow.min_price, flow.max_price, flow.ops.size() + 2, 131'072);
    std::vector<OrderId> live;
    live.reserve(4'000'000);

    std::size_t n = flow.ops.size();
    for (std::size_t i = 0; i < warmup; ++i) {
        execute_op(book, flow.ops[i], live);
        if ((i & 8191) == 0) book.clear_trades();
    }

    RunResult r;
    std::uint64_t trades = 0;
    if (!latency_pass) {
        book.clear_trades();
        auto t0 = Clock::now();
        for (std::size_t i = warmup; i < n; ++i) {
            execute_op(book, flow.ops[i], live);
            if ((i & 8191) == 0) {
                trades += book.trades().size();
                book.clear_trades();
                if (book.open_orders() > r.peak_open) r.peak_open = book.open_orders();
            }
        }
        auto t1 = Clock::now();
        trades += book.trades().size();
        double secs = std::chrono::duration<double>(t1 - t0).count();
        r.throughput_ops_sec = static_cast<double>(n - warmup) / secs;
        r.trades = trades;
    } else {
        for (auto& s : r.samples) s.reserve(n - warmup);
        for (std::size_t i = warmup; i < n; ++i) {
            if ((i & 8191) == 0) book.clear_trades();
            std::uint64_t c0 = rdtsc();
            std::uint8_t type = execute_op(book, flow.ops[i], live);
            std::uint64_t dt = rdtsc() - c0;
            r.samples[type].push_back(dt > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(dt));
        }
    }
    return r;
}

// -------------------------------------------------------------- reporting --

static double pct(std::vector<std::uint32_t>& v, double p) {
    if (v.empty()) return 0;
    std::size_t k = static_cast<std::size_t>(p / 100.0 * static_cast<double>(v.size() - 1));
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
    return static_cast<double>(v[k]);
}

struct Report {
    std::string name;
    double throughput = 0;
    std::uint64_t trades = 0;
    std::size_t peak_open = 0;
    double p50[OP_TYPES + 1], p90[OP_TYPES + 1], p99[OP_TYPES + 1], p999[OP_TYPES + 1], pmax[OP_TYPES + 1];
    std::size_t count[OP_TYPES + 1];
};

static Report summarize(const char* name, RunResult&& tp, RunResult&& lat, double cyc_per_ns) {
    Report rep;
    rep.name = name;
    rep.throughput = tp.throughput_ops_sec;
    rep.trades = tp.trades;
    rep.peak_open = tp.peak_open;
    std::vector<std::uint32_t> all;
    for (int t = 0; t < OP_TYPES; ++t) all.insert(all.end(), lat.samples[t].begin(), lat.samples[t].end());
    for (int t = 0; t <= OP_TYPES; ++t) {
        auto& v = t < OP_TYPES ? lat.samples[t] : all;
        rep.count[t] = v.size();
        rep.p50[t] = pct(v, 50) / cyc_per_ns;
        rep.p90[t] = pct(v, 90) / cyc_per_ns;
        rep.p99[t] = pct(v, 99) / cyc_per_ns;
        rep.p999[t] = pct(v, 99.9) / cyc_per_ns;
        rep.pmax[t] = v.empty() ? 0 : static_cast<double>(*std::max_element(v.begin(), v.end())) / cyc_per_ns;
    }
    return rep;
}

static void print_report(const Report& r) {
    std::printf("\n=== %s ===\n", r.name.c_str());
    std::printf("throughput: %.2f M ops/sec   (trades: %llu, peak open orders: %zu)\n",
                r.throughput / 1e6, static_cast<unsigned long long>(r.trades), r.peak_open);
    std::printf("latency (ns)  %10s %10s %10s %10s %10s %12s\n", "p50", "p90", "p99", "p99.9", "max", "samples");
    for (int t = OP_TYPES; t >= 0; --t) {
        const char* label = t == OP_TYPES ? "all ops" : kOpNames[t];
        int row = t == OP_TYPES ? OP_TYPES : t;
        std::printf("  %-10s  %10.0f %10.0f %10.0f %10.0f %10.0f %12zu\n", label,
                    r.p50[row], r.p90[row], r.p99[row], r.p999[row], r.pmax[row], r.count[row]);
    }
}

// Element-wise median across repetitions, to damp frequency-scaling and
// scheduler noise between runs.
static Report median_report(std::vector<Report>& reps) {
    auto med = [&](auto get) {
        std::vector<double> v;
        for (auto& r : reps) v.push_back(get(r));
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    };
    Report m = reps[0];
    m.throughput = med([](Report& r) { return r.throughput; });
    for (int t = 0; t <= OP_TYPES; ++t) {
        m.p50[t] = med([&](Report& r) { return r.p50[t]; });
        m.p90[t] = med([&](Report& r) { return r.p90[t]; });
        m.p99[t] = med([&](Report& r) { return r.p99[t]; });
        m.p999[t] = med([&](Report& r) { return r.p999[t]; });
        m.pmax[t] = med([&](Report& r) { return r.pmax[t]; });
    }
    return m;
}

int main(int argc, char** argv) {
    std::size_t total = 11'000'000;
    std::size_t warmup = 1'000'000;
    if (argc > 1) total = warmup + static_cast<std::size_t>(std::stoull(argv[1]));

#if defined(_WIN32)
    // Reduce scheduler-preemption noise in tail percentiles.
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
#endif

    std::printf("generating %zu ops (%zu warmup + %zu measured)...\n", total, warmup, total - warmup);
    Flow flow = generate_flow(total, 42);

    double cyc = calibrate_cycles_per_ns();
    std::printf("tsc calibration: %.3f cycles/ns\n", cyc);

    // Repetitions are interleaved (pool, heap, pool, heap, ...) so slow drift
    // in CPU frequency or background load hits both configs equally.
    constexpr int kReps = 3;
    std::vector<Report> pool_reps, heap_reps;
    for (int rep = 0; rep < kReps; ++rep) {
        std::printf("rep %d/%d...\n", rep + 1, kReps);
        pool_reps.push_back(summarize("object pool (no per-order heap allocation)",
                                      run_config<PoolAllocator>(flow, warmup, false),
                                      run_config<PoolAllocator>(flow, warmup, true), cyc));
        heap_reps.push_back(summarize("heap baseline (new/delete per order)",
                                      run_config<HeapAllocator>(flow, warmup, false),
                                      run_config<HeapAllocator>(flow, warmup, true), cyc));
        std::printf("  pool %.2f M ops/s (p99 %.0f ns)   heap %.2f M ops/s (p99 %.0f ns)\n",
                    pool_reps.back().throughput / 1e6, pool_reps.back().p99[OP_TYPES],
                    heap_reps.back().throughput / 1e6, heap_reps.back().p99[OP_TYPES]);
    }
    Report pool = median_report(pool_reps);
    Report heap = median_report(heap_reps);

    std::printf("\nmedian of %d interleaved repetitions:", kReps);
    print_report(heap);
    print_report(pool);

    std::printf("\npool vs heap: p50 %+.0f%%, p99 %+.0f%%, p99.9 %+.0f%%, throughput %+.0f%%\n",
                100.0 * (pool.p50[OP_TYPES] / heap.p50[OP_TYPES] - 1.0),
                100.0 * (pool.p99[OP_TYPES] / heap.p99[OP_TYPES] - 1.0),
                100.0 * (pool.p999[OP_TYPES] / heap.p999[OP_TYPES] - 1.0),
                100.0 * (pool.throughput / heap.throughput - 1.0));
    return 0;
}
