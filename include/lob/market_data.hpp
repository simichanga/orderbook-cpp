#pragma once

#include "lob/core.hpp"

#include <concepts>

namespace lob {

// a trade sink is anything callable with a Trade. it runs once per fill,
// inline in the matching loop, so whatever it does is on the hot path.
//
// this is where market-data publishing hangs off the engine: a sink can push
// the trade onto a ring buffer read by a publisher thread (see
// spsc_queue.hpp), write it to a journal, or just count it. it is a
// compile-time policy rather than a virtual interface so the matching loop
// never pays for an indirect call.
//
// a sink must not call back into the book that is invoking it.
template <typename F>
concept TradeSink = std::invocable<F&, const Trade&>;

struct NullSink
{
    static void operator()(const Trade&) noexcept {}
};

} // namespace lob
