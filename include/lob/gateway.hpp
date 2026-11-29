#pragma once

#include "lob/core.hpp"
#include "lob/market_data.hpp"
#include "lob/order_book.hpp"
#include "lob/risk.hpp"
#include "lob/sequencer.hpp"

#include <utility>

namespace lob {

// the order-entry boundary: what a client or strategy talks to. the engine
// behind it stays a pure matcher.
//
// flow: sequence -> risk -> engine. a request is sequenced before risk sees
// it, so a journal built on Seq records rejects too and has no gaps.
//
// one gateway fronts one book (one instrument). routing across instruments
// would be a layer above this.
template <RiskCheck Risk = NoRiskCheck, Sequencer Seq = MonotonicSequencer, typename Book = OrderBook>
class OrderGateway
{
public:
    OrderGateway() = default;

    explicit OrderGateway(Risk risk, Seq seq = {}, Book book = Book{})
        : engine_{ std::move(book) }, risk_{ std::move(risk) }, sequencer_{ std::move(seq) }
    {}

    template <TradeSink Sink = NullSink>
    SubmitResult submit(const OrderRequest& request, Sink&& sink = {})
    {
        [[maybe_unused]] const SequenceId seq = sequencer_(request);

        if (!risk_(request))
            return { SubmitStatus::RejectedByRisk };

        return engine_.submit(request, std::forward<Sink>(sink));
    }

    bool cancel(OrderHandle h) { return engine_.cancel(h); }

    [[nodiscard]] const Book& book() const noexcept { return engine_; }
    [[nodiscard]] const Risk& risk() const noexcept { return risk_; }
    [[nodiscard]] const Seq&  sequencer() const noexcept { return sequencer_; }

private:
    Book engine_;
    Risk risk_{};
    Seq  sequencer_{};
};

} // namespace lob
