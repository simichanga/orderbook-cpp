// two threads, one SpscQueue, as many 8-byte messages as fit through it.
// run with and without cache-line padding between the producer and consumer
// counters to see what false sharing costs, and with the consumer popping one
// element at a time vs draining everything available with consume_all.
// pass two CPU numbers to pin the threads (Linux and Windows), ideally two
// different physical cores.

#include "latency.hpp"

#include "lob/spsc_queue.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <print>
#include <thread>
#include <vector>

using namespace lob;

namespace {

constexpr std::uint64_t kMessages = 100'000'000;
constexpr int           kRuns     = 5;

template <bool Padded, bool Batched>
double run_once(int cpu_producer, int cpu_consumer)
{
    auto q = std::make_unique<SpscQueue<std::uint64_t, 4096, Padded>>();

    std::uint64_t checksum = 0;
    std::thread   consumer([&] {
        if (cpu_consumer >= 0) bench::pin_to_cpu(cpu_consumer);
        std::uint64_t got = 0;
        while (got < kMessages)
        {
            if constexpr (Batched)
                got += q->consume_all([&](std::uint64_t v) { checksum += v; });
            else if (std::uint64_t* v = q->front())
            {
                checksum += *v;
                q->pop();
                ++got;
            }
        }
    });

    if (cpu_producer >= 0) bench::pin_to_cpu(cpu_producer);
    const auto t0 = std::chrono::steady_clock::now();
    for (std::uint64_t i = 0; i < kMessages; ++i)
        while (!q->try_push(i)) {}
    consumer.join();
    const auto t1 = std::chrono::steady_clock::now();

    if (checksum != kMessages * (kMessages - 1) / 2) std::println("checksum mismatch!");
    return static_cast<double>(kMessages) / std::chrono::duration<double>(t1 - t0).count() / 1e6;
}

template <bool Padded, bool Batched>
void report(const char* name, int a, int b)
{
    std::vector<double> runs;
    for (int i = 0; i < kRuns; ++i) runs.push_back(run_once<Padded, Batched>(a, b));
    std::sort(runs.begin(), runs.end());
    std::println("  {:<26} median {:6.1f} M msg/s   (min {:6.1f}, max {:6.1f})", name, runs[kRuns / 2], runs.front(),
                 runs.back());
}

} // namespace

int main(int argc, char** argv)
{
    const int a = argc > 2 ? std::atoi(argv[1]) : -1;
    const int b = argc > 2 ? std::atoi(argv[2]) : -1;
    std::println("{} x 8-byte messages, capacity 4096, {} runs each, cpus {} -> {}", kMessages, kRuns, a, b);
    report<true, false>("padded, pop one at a time", a, b);
    report<false, false>("unpadded, pop one at a time", a, b);
    report<true, true>("padded, consume_all", a, b);
    report<false, true>("unpadded, consume_all", a, b);
}
