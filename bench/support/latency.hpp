#pragma once

// timing helpers shared by the latency harness and the ITCH replay tool.
//
// clock: rdtsc / rdtscp with lfence, so the timed instructions can't drift
// out of the window. ticks are converted to ns with a ratio
// calibrated against steady_clock at startup. on non-x86 it falls back to
// steady_clock. the timer's own cost is measured and reported next to the
// results rather than subtracted from them.
//
// histogram: one bucket per tick up to 2^16 ticks (~17us at 4GHz), exact
// values kept above that. percentiles are exact, memory is fixed, and
// recording is one increment, so it can sit inside a replay of hundreds of
// millions of messages.

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#define LOB_HAVE_RDTSC 1
#else
#define LOB_HAVE_RDTSC 0
#endif

namespace lob::bench {

// start/stop pair: lfence;rdtsc at the start keeps earlier work out of the
// window, rdtscp;lfence at the end waits for the timed work to retire and
// keeps later work out
inline std::uint64_t start_ticks() noexcept
{
#if LOB_HAVE_RDTSC
    _mm_lfence();
    return __rdtsc();
#else
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

inline std::uint64_t stop_ticks() noexcept
{
#if LOB_HAVE_RDTSC
    unsigned int aux;
    const std::uint64_t t = __rdtscp(&aux);
    _mm_lfence();
    return t;
#else
    return static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

inline std::uint64_t now_ticks() noexcept { return start_ticks(); }

// ticks per nanosecond
inline double calibrate_ticks_per_ns()
{
#if LOB_HAVE_RDTSC
    using clock   = std::chrono::steady_clock;
    const auto t0 = clock::now();
    const auto c0 = now_ticks();
    std::this_thread::sleep_for(std::chrono::milliseconds(250));
    const auto c1 = now_ticks();
    const auto t1 = clock::now();
    const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    return static_cast<double>(c1 - c0) / ns;
#else
    return 1.0;
#endif
}

class Histogram
{
    static constexpr std::size_t kBuckets = 1 << 16;

public:
    Histogram() : counts_(kBuckets, 0) {}

    void record(std::uint64_t ticks) noexcept
    {
        if (ticks < kBuckets) [[likely]]
            ++counts_[ticks];
        else
            overflow_.push_back(ticks);
        ++n_;
        sum_ += ticks;
        max_ = std::max(max_, ticks);
    }

    [[nodiscard]] std::uint64_t count() const noexcept { return n_; }
    [[nodiscard]] std::uint64_t max() const noexcept { return max_; }
    [[nodiscard]] double        mean() const noexcept { return n_ ? static_cast<double>(sum_) / static_cast<double>(n_) : 0.0; }

    // q in [0, 1]; the smallest value v with at least q*n samples <= v
    [[nodiscard]] std::uint64_t percentile(double q)
    {
        if (n_ == 0) return 0;
        const auto rank = std::max<std::uint64_t>(1, static_cast<std::uint64_t>(std::ceil(q * static_cast<double>(n_))));
        std::uint64_t seen = 0;
        for (std::size_t i = 0; i < kBuckets; ++i)
        {
            seen += counts_[i];
            if (seen >= rank) return i;
        }
        std::sort(overflow_.begin(), overflow_.end());
        return overflow_[rank - seen - 1];
    }

    void merge(const Histogram& o)
    {
        for (std::size_t i = 0; i < kBuckets; ++i) counts_[i] += o.counts_[i];
        overflow_.insert(overflow_.end(), o.overflow_.begin(), o.overflow_.end());
        n_ += o.n_;
        sum_ += o.sum_;
        max_ = std::max(max_, o.max_);
    }

private:
    std::vector<std::uint64_t> counts_;
    std::vector<std::uint64_t> overflow_;
    std::uint64_t              n_{};
    std::uint64_t              sum_{};
    std::uint64_t              max_{};
};

struct Summary
{
    std::uint64_t count;
    double        mean, p50, p90, p99, p999, p9999, max; // ns
};

inline Summary summarize(Histogram& h, double ticks_per_ns)
{
    auto ns = [&](std::uint64_t t) { return static_cast<double>(t) / ticks_per_ns; };
    return { h.count(),          h.mean() / ticks_per_ns, ns(h.percentile(0.50)),  ns(h.percentile(0.90)),
             ns(h.percentile(0.99)), ns(h.percentile(0.999)), ns(h.percentile(0.9999)), ns(h.max()) };
}

// cost of an empty timed region, in ticks (median of many)
inline std::uint64_t timer_overhead_ticks()
{
    Histogram h;
    for (int i = 0; i < 200'000; ++i)
    {
        const auto t0 = start_ticks();
        const auto t1 = stop_ticks();
        h.record(t1 - t0);
    }
    return h.percentile(0.5);
}

// hint to the core that this thread is spinning (PAUSE on x86, YIELD on ARM)
inline void cpu_relax() noexcept
{
#if defined(LOB_HAVE_RDTSC)
    _mm_pause();
#elif defined(__aarch64__)
    asm volatile("yield");
#endif
}

// pins the calling thread to one CPU. best effort; returns false if it can't.
bool pin_to_cpu(int cpu) noexcept;

} // namespace lob::bench

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
inline bool lob::bench::pin_to_cpu(int cpu) noexcept
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<std::size_t>(cpu), &set);
    return pthread_setaffinity_np(pthread_self(), sizeof set, &set) == 0;
}
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX // windows.h otherwise defines min and max as macros
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
inline bool lob::bench::pin_to_cpu(int cpu) noexcept
{
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR{ 1 } << cpu) != 0;
}
#else
inline bool lob::bench::pin_to_cpu(int) noexcept { return false; }
#endif
