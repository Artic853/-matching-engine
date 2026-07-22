# Resume Bullets — Limit Order Book Matching Engine

STAR format (Situation → Task → Action → Result). All figures are measured on an
Intel i5-1335U, MSVC `/O2`, median of 3 interleaved repetitions over 10M
operations. See [README.md](README.md) for full methodology.

---

## Bullet 1 — Core build (lead with this one)

- **Situation:** Electronic trading venues must match millions of orders per
  second with sub-microsecond tail latency; naive `std::map`-based books spend
  most of their time in tree traversal and allocation.
- **Task:** Build a single-instrument limit order book from scratch in C++20
  that sustains exchange-grade throughput and holds p99 latency under 1µs.
- **Action:** Designed a cache-friendly book around dense per-tick price-level
  arrays (O(1) price lookup, no comparators), intrusive doubly-linked FIFO
  queues (O(1) cancel, time priority is list order), per-side bitmaps with
  hardware bit-scan intrinsics (`countl_zero`) for best-price tracking, and a
  flat vector for order-ID lookup — eliminating hash maps, virtual dispatch, and
  smart pointers from the matching path entirely.
- **Result:** Sustained **6.68M operations/sec** with **p50 57ns, p99 554ns, and
  p99.9 1.0µs** across a realistic mixed flow (50% adds, 32% cancels, 12%
  modifies, 6% market orders) executing 5.2M trades, validated by 13 correctness
  tests covering price-time priority, partial fills, and exchange modify
  semantics.

## Bullet 2 — Optimization pass (the strongest single line)

- **Situation:** Profiling showed per-order `new`/`delete` dominating the hot
  path, with allocator behavior driving unpredictable latency spikes.
- **Task:** Eliminate steady-state heap allocation without breaking pointer
  stability for the ~69k orders resting in the book at peak.
- **Action:** Implemented a chunked object pool with a LIFO free list —
  recycling freed orders while they are still cache-warm, and never moving live
  chunks so raw `Order*` handles held by the book stay valid. Benchmarked it
  head-to-head against a `new`/`delete` baseline compiled into the same binary,
  running both configurations interleaved over identical deterministic flow to
  cancel out CPU frequency drift.
- **Result:** Cut **p99 latency 34% (846ns → 554ns)**, p50 **41% (96ns → 57ns)**,
  p99.9 **37% (1585ns → 1002ns)**, and raised throughput **40% (4.76M → 6.68M
  ops/sec)** — with both configurations verified to produce byte-identical trade
  output (5,193,926 trades).

## Bullet 3 — Tail-latency debugging (great interview story)

- **Situation:** Initial runs showed multi-millisecond outliers in p99.9 and max
  latency despite a healthy median — the classic tail-latency failure mode.
- **Task:** Isolate and eliminate the sources of tail latency rather than
  optimizing the average.
- **Action:** Traced two distinct root causes through per-operation timestamps:
  (1) the order-ID lookup vector doubling mid-operation, putting 80MB `memcpy`s
  inside individual order submissions; and (2) an oversized 192MB object pool
  that spread a 69k-order working set across enough pages that **TLB pressure
  made pooled tails worse than the heap baseline**. Fixed by pre-sizing the ID
  table up front and right-sizing the pool to the measured live-set peak.
- **Result:** Reduced max latency from **~23ms to under 1ms** and turned the
  pool from a tail-latency regression into a 34% p99 improvement — demonstrating
  that allocator sizing, not just allocator choice, governs tail behavior.

## Bullet 4 — Measurement rigor (use if the role is quant/infra-heavy)

- **Situation:** Benchmark numbers are only credible if the harness does not
  distort what it measures.
- **Task:** Build a measurement methodology defensible enough to publish.
- **Action:** Pre-generated all order flow so RNG cost never entered a timed
  region; split throughput and latency into separate passes over identical flow
  so `__rdtsc()` overhead (~10–20ns/sample) stayed out of the throughput figure;
  calibrated TSC against `steady_clock`; reported per-operation-type percentile
  distributions (p50/p90/p99/p99.9/max) rather than averages; and took the
  median of interleaved repetitions to control for thermal throttling.
- **Result:** Produced a reproducible harness where the pool-vs-heap delta held
  stable across every repetition, making the reported improvements defensible
  under scrutiny.

---

## Compressed single-line versions (for a one-page resume)

Pick 1–2 depending on space:

- Built a low-latency limit order book matching engine in C++20 (price-time
  priority, intrusive FIFO price levels, bitmap-accelerated best-price
  tracking), sustaining **6.7M ops/sec at p99 554ns** over 10M-operation flows.
- Eliminated per-order heap allocation via a chunked object pool, improving
  **p99 latency 34% (846→554ns) and throughput 40% (4.76→6.68M ops/sec)**
  against a `new`/`delete` baseline benchmarked in the same binary.
- Diagnosed multi-millisecond tail-latency spikes to mid-operation vector
  reallocation and TLB pressure from an oversized allocator pool; **cut max
  latency from 23ms to under 1ms** by pre-sizing structures to measured peaks.
- Designed a benchmark harness measuring **latency percentiles (p50/p99/p99.9),
  not averages**, with interleaved A/B repetitions to control for CPU frequency
  drift.

---

## Interview talking points

Questions this project invites, and where the answers live:

| Likely question | Where to go |
|---|---|
| "Why not `std::map` for price levels?" | Dense array = O(1) index vs O(log n) traversal + pointer chasing; tradeoff is a fixed price band, which real venues handle by re-centering |
| "How do you cancel in O(1)?" | Intrusive list node + flat ID→pointer table; unlink is two pointer writes, no search, no allocation |
| "How do you find the next best price?" | Per-side bitmap, one bit per tick, scanned 64 ticks at a time with `countl_zero`/`countr_zero` |
| "Why percentiles instead of average?" | A mean hides the tail; in trading the p99 is what determines whether you miss a fill |
| "What surprised you?" | The oversized-pool TLB regression — a *bigger* pool made tails worse, which is counterintuitive until you think about page coverage |
| "What would you do next?" | Symbol sharding across threads, self-trade prevention, iceberg orders, re-centering price band |
