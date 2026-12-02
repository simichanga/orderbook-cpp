# lob

[![ci](https://github.com/simichanga/orderbook-cpp/actions/workflows/ci.yml/badge.svg)](https://github.com/simichanga/orderbook-cpp/actions/workflows/ci.yml)

A limit order book in C++26: a price-time priority matching engine, a pre-trade gateway in front of it, an ITCH 5.0 decoder that rebuilds per-symbol books from Nasdaq's market data feed, and an SPSC ring buffer for moving messages between threads. Header-only, no dependencies outside the standard library (tests and benchmarks pull in GoogleTest and Google Benchmark).

I wrote it to learn how exchange matching engines are put together and to have something concrete to measure, so the repo has as much benchmark and test code as engine code.

## What's here

- **Matching engine** (`order_book.hpp`). Limit and market orders, GTC / IOC / FOK, cancel, partial cancel (`reduce`), amend (`modify`: in place if only the size goes down, otherwise cancel and re-enter), plus depth queries. Fills are streamed to a caller-supplied sink as they happen; the engine itself does no I/O and does not allocate on the matching path.
- **Three price-level storages** behind one `PriceLevels` concept, so the same engine code and the same tests run over each:
  - `MapLevels`: `std::map` keyed by price, the textbook version
  - `VectorLevels`: a sorted vector stored worst-to-best, so the best level is `back()`
  - `TickLevels`: one slot per tick over a fixed price band, plus an occupancy bitmap
- **Gateway** (`gateway.hpp`): sequencer, then risk check, then engine, each a compile-time policy. `OrderLimits` is a simple size limit and price collar.
- **ITCH 5.0** (`itch.hpp`, `itch_books.hpp`): a decoder for the order-book messages of Nasdaq TotalView-ITCH 5.0, and `FeedBooks`, which maintains one book per symbol from the decoded stream. `tools/itch_replay` runs a whole trading day through it.
- **SPSC queue** (`spsc_queue.hpp`): bounded, lock-free, wait-free, with an unpadded variant for measuring false sharing.

## Building

Needs a C++26 compiler (GCC 16 or clang 22; older ones are missing structured binding packs, which the ITCH decoder depends on), CMake 3.30 or newer, and Ninja.

```
cmake --preset gcc-release        # or clang-release, gcc-asan, gcc-tsan, clang-asan, ...
cmake --build --preset gcc-release
ctest --preset gcc-release
./build/gcc-release/lob_demo
```

On Windows, `build_debug.bat` and `build_release.bat` use the clang presets. If you don't have GCC 16 there is a Dockerfile with it (and `docker/Dockerfile.clang` for clang 22 with libc++, the same setup as CI):

```
docker build -t lob-gcc16 docker
docker run --rm -v "$PWD:/src" -w /src lob-gcc16 \
    sh -c "cmake --preset gcc-release && cmake --build --preset gcc-release && ctest --preset gcc-release"
```

## Design notes

**Handles, not ids.** `submit()` returns an `OrderHandle{index, generation}` for an order that rests. The index is the order's slot in a contiguous pool (`order_pool.hpp`); the generation is bumped every time that slot is freed. So finding the order on cancel is a single compare of the handle's generation with the slot's, with no hash map, and a stale handle (order already filled or cancelled, slot since reused) can't touch the wrong order. Unlinking it from its queue is O(1) too. The one step that depends on the level storage is finding the order's price level to update its total: O(1) in the tick array, O(log L) in the map, a short scan from the top or a binary search in the vector.

**Intrusive FIFO per level.** Each price level is the head and tail of a doubly linked list threaded through the pool slots (`Order::prev/next`), so adding to the back, removing from the middle on cancel, and popping the front on a fill are all O(1) with no allocation. The pool's free list reuses the same `next` field.

**Buy and sell written once.** Matching logic is `template <Side S>` with `OppositeSide<S>`, `is_better<S>` and `crosses<S>` resolved at compile time. A runtime `Side` turns into a template argument in exactly one place (`dispatch()`), and nothing below it branches on side.

**Policies instead of virtual calls.** The trade sink, risk check, sequencer and level storage are all concepts plus template parameters. Everything is visible to the inliner and there is no indirect call per order. Swapping the risk check is a template argument, not a vtable.

**Checking the engine.** Besides unit tests, `tests/test_differential.cpp` runs the book and a deliberately naive reference implementation (one flat vector, linear scans) side by side on random streams of submits, cancels, reduces and modifies in a narrow price band, and requires identical statuses, fills and depth at every step: 200k operations per storage. `validate()` walks the whole book and checks every structural invariant (links agree both ways, level totals match their orders, levels strictly ordered, order counts add up); the tests call it constantly. CI runs everything under ASan and UBSan, and the queue tests under TSan.

**ITCH without a parser per message.** Each ITCH message is a plain struct with its members declared in wire order using wire-sized types (`Timestamp` is 6 bytes, `Price4` is 4-decimal fixed point, `Alpha<N>` is space-padded text). One generic reader walks any struct with C++26 structured binding packs (`auto& [...fields] = msg;`) and decodes each field big-endian, so adding a message type means declaring a struct. The struct sizes are computed the same way and `static_assert`ed against the lengths in the spec. Message types the handler has no overload for are skipped by length without being decoded. `describe()` prints any message; on GCC 16 it uses static reflection (P2996) to include the field names, and on clang it prints the values only.

**The SPSC queue.** Head and tail are monotonic 64-bit counters, each written by one side only. The producer constructs the element and then publishes it with a release store of `tail`; the consumer's acquire load of `tail` makes the element visible before it reads it. The same pair runs the other way for slot reuse. Each side keeps a plain cached copy of the other side's counter and only reloads the atomic when the cache says full or empty, which keeps each core mostly on its own cache line. To check that the TSan test means something, I weakened the producer's release store to relaxed in a scratch copy and TSan reported the data race on the slot immediately.

## Performance

All numbers below are from one machine and should be read as relative, not absolute:

- AMD Ryzen 5 5600X (6 cores / 12 threads), Windows 11, inside Docker Desktop's WSL2 VM (Linux 6.6)
- GCC 16.2, `-O3` (CMake Release), benchmark thread pinned with `taskset`/`sched_setaffinity`
- not an isolated core: the OS, Docker and a VM are all running, which shows up in the far tail (p99.99 and max)

Timing is `lfence; rdtsc` ... `rdtscp; lfence` around each operation. On this CPU the TSC advances in steps of about 10 ns, so percentiles are quantized to 10 ns, and an empty timed region measures 40 ns. That 40 ns is **included** in the latency numbers rather than subtracted, so read the small values as upper bounds. The Google Benchmark numbers further down don't have that problem because they time millions of iterations at once.

### Per-operation latency

`bench/latency.cpp`: 5M operations (first 10% are warm-up), a book that settles at about 20k resting orders over about 50 levels a side. 60% passive adds placed a few ticks behind the touch, 30% cancels of a random live order, 10% marketable IOC orders that usually take 1 to 3 resting orders. The same op stream runs against each storage. Nanoseconds, timer overhead included:

| storage | op | p50 | p90 | p99 | p99.9 |
|---|---|---:|---:|---:|---:|
| map | add | 90 | 130 | 220 | 590 |
| map | cancel | 110 | 160 | 250 | 670 |
| map | match | 120 | 220 | 380 | 820 |
| vector | add | 70 | 120 | 180 | 380 |
| vector | cancel | 100 | 150 | 220 | 440 |
| vector | match | 120 | 200 | 310 | 640 |
| tick | add | 60 | 70 | 100 | 230 |
| tick | cancel | 70 | 100 | 130 | 250 |
| tick | match | 120 | 210 | 330 | 650 |

### Where the storages differ

`bench/bench_book.cpp`, Google Benchmark, median of 3 repetitions, time per iteration:

| benchmark | what it does | map | vector | tick |
|---|---|---:|---:|---:|
| AddCancel/8 | add then cancel, prices spread over 8 levels | 78 ns | 75 ns | 53 ns |
| AddCancel/1024 | same, spread over 1024 levels | 257 ns | 271 ns | 51 ns |
| MatchOne/1 | take the only order at the touch, re-add it | 86 ns | 44 ns | 58 ns |
| MatchOne/100 | take 1 of 100 orders at the touch, re-add it | 29 ns | 44 ns | 49 ns |
| Sweep/50 | market order through 50 levels, rebuild them | 5966 ns | 2915 ns | 2040 ns |
| DeepInsertCancel/16 | create and remove a level at a random depth, 16 levels | 126 ns | 112 ns | 47 ns |
| DeepInsertCancel/4096 | same with 4096 levels | 498 ns | 3375 ns | 48 ns |

What I take from it:

- **The tick array is flat.** Lookup is an index computation, so add and cancel cost the same whether the book has 8 levels or 4096. Finding the next level when the best one empties is a bitmap scan, 64 ticks per instruction. The cost is memory (32 bytes per tick per side, used or not) and a hard price band, which is fine for an exchange engine that enforces price limits anyway, but not for a feed handler that doesn't know a symbol's range up front.
- **The sorted vector wins at the top of the book.** Levels are contiguous and the best one is `back()`, so taking out the touch is a `pop_back` and a sweep walks memory linearly; it is the fastest for creating and destroying the best level (MatchOne/1) and 2x faster than the map on a 50-level sweep. It falls apart for inserts deep in a big book (3.4 us at 4096 levels, from shifting the elements above), which is why it scans a few levels from the top before falling back to binary search.
- **`std::map` is never the best**, but it is never pathological either, and it makes no assumptions about prices. Its weak spot is level creation and destruction: every new level is a node allocation (MatchOne/1 vs MatchOne/100 is that allocation). It stays the default because replaying a feed needs a storage that works for any symbol without configuration.
- **Matching itself costs about the same everywhere** (the "match" rows in the latency table): once the best level is found, walking its FIFO is the same intrusive list in all three.

### Replaying a real trading day

Nasdaq publishes full-day ITCH 5.0 sample files at [emi.nasdaq.com/ITCH](https://emi.nasdaq.com/ITCH/). The numbers below are for the Nasdaq BX session of 30 July 2019 (`Nasdaq BX ITCH/20190730.BX_ITCH_50.gz`, 391 MB compressed, 0.84 GB raw), which is the same message format as the main Nasdaq feed at about a twelfth of the size.

```
gunzip -k data/20190730.BX_ITCH_50.gz
./build/gcc-release/itch_replay data/20190730.BX_ITCH_50 --levels vector
./build/gcc-release/itch_replay data/20190730.BX_ITCH_50 --until 12:00 --symbol AAPL
```

What the replay checks:

- 28,734,686 messages, 0 malformed. 23.8M of them touch a book: 10.6M adds, 10.2M deletes, 2.0M replaces, 682k executions, 299k partial cancels.
- 0 references to an order that was never added, which is what you would expect if every add, replace and delete is decoded and applied correctly.
- All 7,497 books pass `validate()`, and at the close every one of them is empty, as it should be once the exchange has removed the day's orders.
- Stopped at noon (`--until 12:00`), 44,058 orders are resting across 7,172 books and none of the books is crossed (best bid below best ask everywhere).

Throughput, whole file, median of 3 runs, single thread, no per-message timing:

| level storage | order-ref map | throughput |
|---|---|---:|
| map | `std::unordered_map` | 2.9 M msg/s |
| map | `IdMap` | 3.5 M msg/s |
| vector | `std::unordered_map` | 4.1 M msg/s |
| vector | `IdMap` | 5.0 M msg/s |

The order-ref map turns an ITCH order reference into a book and a handle. It started as `std::unordered_map`, which allocates a node per add; `IdMap` (`id_map.hpp`) is open addressing with linear probing and backward-shift deletion. My first attempt was slower than the `std::unordered_map`, because I had reserved it for millions of orders and every probe went to a cold part of a 192 MB table. Sized for the live order count (44k at midday on this file), it is the faster of the two.

Time to apply one decoded message (hash lookup plus book update), vector levels, ns, timer overhead included:

| message | count | p50 | p90 | p99 | p99.9 |
|---|---:|---:|---:|---:|---:|
| add | 10,629,593 | 190 | 310 | 530 | 1,600 |
| execute | 681,693 | 220 | 430 | 680 | 1,300 |
| cancel | 299,199 | 190 | 400 | 610 | 1,180 |
| delete | 10,164,658 | 210 | 410 | 650 | 1,250 |
| replace | 2,046,443 | 350 | 570 | 890 | 2,050 |

These are two to three times the synthetic numbers above. My explanation, which I have not confirmed with hardware counters (the VM doesn't expose them): the synthetic benchmark is one hot book, while here consecutive messages hit different symbols among 7,497 books, so each message pays for a few cache misses (hash slot, order slot, price level) that the synthetic run never sees.

**The main Nasdaq feed.** The same replay on the full Nasdaq day of 30 January 2019 (`Nasdaq ITCH/01302019.NASDAQ_ITCH50.gz`, 4.76 GB compressed, 11.25 GB raw), vector levels:

- 368,366,634 messages, 0 malformed, 0 unknown order references, all 8,695 books valid and empty at the close.
- At noon, 1.64M orders are resting, the deepest side has 2,795 price levels, and no book is crossed. AAPL sits at 162.30 / 162.31.
- 2.4 M msg/s single-threaded (median of 3 runs, 153 to 156 s for the file), about half the BX rate. Per message, p50/p99 is 310/860 ns for an add and 410/1,170 ns for a delete.

The slowdown against BX fits the cache explanation above: the live working set is about 37x larger (1.64M resting orders at noon vs 44k), and books this deep are where the sorted vector's insert cost starts to show. I haven't run the map storage over this file.

With `--threaded` the replay runs the way a feed handler would: one thread reads and decodes the file and pushes the decoded messages through an `SpscQueue`, a second thread pops them and applies them to the books, draining whatever is queued with `consume_all()` so it publishes its position once per batch rather than once per message. Interleaved runs, vector levels, three each: 4.8 M msg/s median single-threaded, 5.3 M msg/s with two threads. (These were measured in a later session than the table above, where single-threaded landed at 5.0; run-to-run spread on this machine is around 5 to 10%, so compare numbers within one table, not across them.) The gain is small because decoding is cheap next to applying, so the book thread is the bottleneck either way; what the split buys is that a slow book no longer delays reading from the network, which in a live system is the point.

### SPSC queue

`bench/spsc_throughput.cpp`: 100M 8-byte messages through a 4096-slot queue, producer and consumer pinned to two different physical cores. I ran this one natively on Windows (clang 22), because inside the VM the two "pinned" vCPUs can still be moved between physical cores, and the results swung by 2x from one run to the next. Median of 5 runs, three separate invocations, in M msg/s. "Spin" means the consumer polls an empty queue flat out; "backoff" means it executes 16 PAUSE instructions after each empty poll.

| consumer | counters | spin, run 1 | run 2 | run 3 | backoff, run 1 | run 2 | run 3 |
|---|---|---:|---:|---:|---:|---:|---:|
| `front()` + `pop()` | padded | 27.7 | 28.7 | 29.7 | 59.7 | 51.6 | 87.6 |
| `front()` + `pop()` | unpadded | 30.0 | 31.1 | 25.7 | 30.5 | 32.8 | 30.8 |
| `consume_all()` | padded | 12.0 | 11.1 | 12.4 | 161.8 | 54.9 | 115.2 |
| `consume_all()` | unpadded | 35.3 | 28.4 | 26.8 | 132.8 | 89.4 | 89.1 |

What this shows, and what it doesn't:

- **A spinning consumer is the bottleneck, not the queue.** With the consumer faster than the producer, it sits on an empty queue re-reading the producer's `tail_` line, and every store the producer makes has to win that line back first. Counting calls in an instrumented copy: padded `consume_all` made about 5 empty polls per message and drained 1.6 messages per call, which is about 70 ns per message, the 12 M msg/s above. This is also why batching looked like it halved throughput, but only with padded counters: padding makes each poll cheap, so the consumer polls faster and hurts the producer more, while the unpadded layout slows the polls down by accident and ends up with batches of 5 to 8.
- **With a brief backoff the queue is several times faster** (up to 160 M msg/s for `consume_all`), because the consumer lets messages pile up and takes them in batches of 25 to 40. Padded `consume_all` goes from the slowest row to the fastest.
- **The backoff rows are noisy.** Individual runs ranged from about 20 to 170 M msg/s, and the three invocations of the same row differ by up to 3x, so read them as "several times faster than spinning", not as a precise figure. I did not find out why the spread is so much wider than in the spin rows.
- **Padding only clearly pays off with the backoff**, and only for `front()` + `pop()` (30 vs 52 to 88 M msg/s); in the other rows the padded and unpadded ranges overlap. When I swept the backoff in a scratch copy (1, 4, 16 pauses) the padded `consume_all` result went 15, 22, 147 M msg/s, so the number of pauses matters a lot too. I haven't tuned it further.

## Limitations

Things a production engine would have that this one doesn't:

- **One thread, one instrument per book.** There is no routing layer across symbols and no threading model beyond the queue. The intended shape is one book per core, fed through an SPSC queue.
- **No durable sequencing.** `MonotonicSequencer` is an in-memory counter. A real gateway would journal every sequenced request before acting on it, which with a deterministic engine is enough for replay and failover.
- **No self-trade prevention**, no iceberg, pegged or stop orders, no auction or cross logic.
- **The gateway only exposes submit and cancel.** `modify` exists on the book but would need to go through risk as well before it can be exposed safely.
- **Aggressor orders have no id in trade reports.** Handles exist only for resting orders, so the aggressor side of a `Trade` carries an empty handle. A gateway would tag fills with the request's sequence number.
- **No network layer.** Everything is in-process calls; there is no FIX or binary order-entry protocol in front.
