# Low-Latency Limit Order Book Matching Engine

A price-time priority matching engine in C++20, built around cache-friendly data
structures and zero steady-state heap allocation, with a benchmark harness that
measures throughput and per-operation latency percentiles (p50/p90/p99/p99.9).

## Verify the library

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

The book owns all resting orders. Keep it in a stable location and access it from a single thread. Reversed ranges and the reserved no-price sentinel throw `std::invalid_argument` at construction. Out-of-band requests fail without mutating the book. Size the dense price range and cumulative order index for your workload. The benchmark is a simulation with no exchange connectivity.

## Features

- **Limit and market orders** with price-time (FIFO) priority and partial fills.
  Market orders are immediate-or-cancel: they sweep levels until filled or the
  opposite side is empty, and any remainder is discarded.
- **O(1) cancel** by order id.
- **Exchange-style modify semantics**: a quantity decrease at the same price is
  done in place and keeps time priority; a price change or quantity increase
  loses priority and is treated as a new arrival (and can trade immediately if
  the new price crosses).
- **Benchmark harness** with pre-generated deterministic order flow, separate
  throughput and latency passes, per-op-type percentiles, and a built-in
  before/after comparison of object pooling vs per-order `new`/`delete`.

## Design

The book is optimized for the common case: activity concentrated in a band of
prices around the touch.

| Component | Structure | Why |
|---|---|---|
| Price levels | Dense array indexed by tick, one per side | Price → level is a single array index; no tree walks, no hashing, no comparator |
| Level queue | Intrusive doubly-linked FIFO of orders | Time priority is just list order; cancel is an O(1) unlink with zero allocation |
| Best-price tracking | One bitmap bit per tick + `countl_zero`/`countr_zero` | When a level empties, the next non-empty level is found with hardware bit scans (64 ticks per instruction) instead of stepping tick by tick |
| Order lookup (cancel/modify) | Flat `vector<Order*>` indexed by id | Engine assigns ids sequentially, so no hash map is needed — lookup is one indexed load |
| Order storage | Chunked object pool with a free list | No `new`/`delete` in the hot path; chunks never move, so `Order*` handles stay valid; freed orders are recycled LIFO (still cache-warm) |

An `Order` is 48 bytes: id, remaining qty, price, side, and the two intrusive
list pointers. There is no per-order heap allocation, no `shared_ptr`, and no
virtual dispatch anywhere in the matching path.

## Results

Machine: Intel Core i5-1335U (laptop), 16 GB RAM, Windows 11, MSVC 19.44 `/O2`.
Flow: 10M measured operations (after 1M warmup) — 50% adds around a
random-walk mid (~13% of adds cross the spread), 32% cancels, 12% modifies, 6%
market orders; ~5.2M trades executed; ~69k orders resting at peak. Median of 3
interleaved repetitions.

### Object pool (final)

```
throughput: 6.68 M ops/sec
latency (ns)         p50        p90        p99      p99.9
  all ops             57        158        554       1002
  add                 66        157        452        893
  cancel              36        137        593        981
  modify              49        190        743       1214
  market              85        163        286        548
```

### Heap baseline (new/delete per order)

```
throughput: 4.76 M ops/sec
latency (ns)         p50        p90        p99      p99.9
  all ops             96        290        846       1585
  add                137        299        679       1346
  cancel              36        320       1032       1767
  modify              45        226        781       1357
  market              85        211        446        856
```

**Eliminating per-order heap allocation improved p50 latency 41% (96 → 57 ns),
p99 34% (846 → 554 ns), p99.9 37% (1585 → 1002 ns), and throughput 40%
(4.76 → 6.68 M ops/sec).**

Two other measured lessons from getting here (both were multi-millisecond
p99.9 spikes before being fixed):

1. **Pre-size everything.** Letting the id-lookup vector grow by doubling put
   80 MB `memcpy`s inside individual operations. Reserving it up front cut max
   latency from ~23 ms to under 1 ms.
2. **Size the pool to the live set, not the total.** A 4M-order (192 MB) pool
   for a 69k-order peak spread the working set across so many pages that TLB
   pressure made pool tails *worse* than the heap baseline. Right-sizing to
   128k orders fixed it.

## Benchmark methodology

- Order flow is generated up front (types, prices, quantities, random picks),
  so RNG cost is never inside a measured region.
- Throughput and latency are measured in **separate passes over the same
  deterministic flow** with a fresh book each time: the throughput pass has one
  wall-clock timer around the whole loop, the latency pass wraps each op in
  `__rdtsc()` (calibrated against `steady_clock`). This keeps ~10–20 ns of
  timestamp overhead out of the throughput number.
- Percentiles, not averages: tail latency is the number that matters in
  trading systems, and a mean hides it.
- Pool and heap configurations run **interleaved** (pool, heap, pool, heap, …)
  and the median of 3 repetitions is reported, so CPU frequency drift and
  background load hit both configurations equally.
- Cancels/modifies target randomly chosen live orders; some targets have
  already been filled, which shows up as cheap failed lookups — the same thing
  an exchange sees with stale cancels.

On a laptop, run plugged in with a high-performance power plan; U-series CPUs
downclock aggressively and absolute numbers move between runs (the pool-vs-heap
deltas stay stable because the runs are interleaved).

## Building and running

Windows (MSVC, from any shell):

```
build.bat
bin\tests.exe
bin\benchmark.exe            # optionally: bin\benchmark.exe 5000000  (measured op count)
```

Any platform (CMake, needs a C++20 compiler):

```
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build
```

## Layout

```
include/lob/order_book.hpp   the engine (header-only)
tests/order_book_tests.cpp   correctness tests: priority, partial fills, FIFO,
                             cancel/modify semantics, market IOC, edge cases
bench/benchmark.cpp          throughput + latency-percentile harness
```

## Limitations / possible extensions

- Single instrument, single thread (a real venue shards by symbol; the
  single-book hot path is the interesting part).
- Prices must fall in a fixed band set at construction (dense-array tradeoff;
  a real engine re-centers the band or falls back to a sparse structure for
  far-from-touch orders).
- No self-trade prevention, order expiry (GTC/day), or iceberg orders.
- Trade reports go to an in-memory vector; a real system would hand them to a
  downstream queue.
