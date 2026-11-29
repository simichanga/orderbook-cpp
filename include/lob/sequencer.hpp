#pragma once

#include "lob/core.hpp"

#include <concepts>

namespace lob {

// gives every inbound request a strictly increasing SequenceId before it
// reaches the engine. the engine is deterministic, so a durable log of
// sequenced requests is enough to replay it or run a shadow copy; this
// policy is where that log would be written.
template <typename F>
concept Sequencer =
    std::invocable<F&, const OrderRequest&> &&
    std::same_as<std::invoke_result_t<F&, const OrderRequest&>, SequenceId>;

// in-memory counter. no durability: fine for a simulator, not for anything
// that has to recover after a crash.
class MonotonicSequencer
{
public:
    SequenceId operator()(const OrderRequest&) noexcept { return next_++; }

    // the id the next request will get (equivalently, how many were issued)
    [[nodiscard]] SequenceId next() const noexcept { return next_; }

private:
    SequenceId next_{ 0 };
};

} // namespace lob
