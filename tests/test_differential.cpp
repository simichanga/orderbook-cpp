// randomized differential test: drive the real book and a deliberately dumb
// reference implementation (a flat vector, linear scans, no cleverness) with
// the same random stream of submits, cancels, reduces and modifies, and
// require identical results and fills at every step. the random prices sit in
// a narrow band so most orders cross something.
//
// a few percent of the steps use a guessed handle instead of one the book
// issued, because handles come off the wire (OrderHandle::from_bits) and a
// client can send any 64 bits. the pool used to accept {index, gen + 1} for a
// freed slot and then double-free it; against that pool this test fails on
// its second seed, when find() returns a view of the freed slot.

#include "book_types.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <random>
#include <unordered_map>
#include <vector>

using namespace lob;
using namespace lob::test;

namespace {

using Id = std::uint64_t;

struct Fill
{
    Id       resting;
    Price    price;
    Quantity quantity;
    Side     aggressor;

    friend bool operator==(const Fill&, const Fill&) = default;
};

struct Outcome
{
    SubmitStatus      status{};
    Quantity          filled{};
    std::optional<Id> rested;
    std::vector<Fill> fills;
};

class ReferenceBook
{
public:
    Outcome submit(const OrderRequest& req, Id new_id)
    {
        Outcome out;
        if (req.quantity == 0)
        {
            out.status = SubmitStatus::RejectedZeroQty;
            return out;
        }

        auto can_hit = [&](const Resting& r) {
            if (r.side == req.side) return false;
            if (req.type == OrderType::Market) return true;
            return req.side == Side::Buy ? req.price >= r.price : req.price <= r.price;
        };

        if (req.tif == TimeInForce::FOK)
        {
            Volume avail = 0;
            for (const auto& r : book_)
                if (can_hit(r)) avail += r.remaining;
            if (avail < req.quantity)
            {
                out.status = SubmitStatus::Unfilled;
                return out;
            }
        }

        Quantity left = req.quantity;
        while (left > 0)
        {
            // best price, then earliest arrival
            auto best = book_.end();
            for (auto it = book_.begin(); it != book_.end(); ++it)
            {
                if (!can_hit(*it)) continue;
                if (best == book_.end()) { best = it; continue; }
                const bool better_price = req.side == Side::Buy ? it->price < best->price
                                                                : it->price > best->price;
                if (better_price || (it->price == best->price && it->seq < best->seq))
                    best = it;
            }
            if (best == book_.end()) break;

            const Quantity q = std::min(left, best->remaining);
            left -= q;
            best->remaining -= q;
            out.fills.push_back({ best->id, best->price, q, req.side });
            if (best->remaining == 0) book_.erase(best);
        }

        out.filled = req.quantity - left;
        if (left == 0)
            out.status = SubmitStatus::Accepted;
        else if (req.type == OrderType::Market || req.tif != TimeInForce::GTC)
            out.status = SubmitStatus::Unfilled;
        else
        {
            out.status = SubmitStatus::Accepted;
            out.rested = new_id;
            book_.push_back({ new_id, req.side, req.price, left, seq_++ });
        }
        return out;
    }

    bool cancel(Id id)
    {
        auto it = find(id);
        if (it == book_.end()) return false;
        book_.erase(it);
        return true;
    }

    std::optional<Quantity> reduce(Id id, Quantity by)
    {
        auto it = find(id);
        if (it == book_.end()) return std::nullopt;
        if (by >= it->remaining)
        {
            book_.erase(it);
            return Quantity{ 0 };
        }
        it->remaining -= by;
        return it->remaining;
    }

    Outcome modify(Id id, Price price, Quantity qty, Id new_id)
    {
        auto it = find(id);
        if (it == book_.end()) return { SubmitStatus::RejectedUnknownOrder };
        if (qty == 0) return { SubmitStatus::RejectedZeroQty };
        if (price == it->price && qty <= it->remaining)
        {
            it->remaining = qty;
            return { SubmitStatus::Accepted, 0, id };
        }
        const Side side = it->side;
        book_.erase(it);
        return submit({ .side = side, .price = price, .quantity = qty }, new_id);
    }

    // aggregated depth, best first, as (price, qty, count)
    std::vector<LevelView> depth(Side side) const
    {
        std::vector<LevelView> out;
        for (const auto& r : book_)
        {
            if (r.side != side) continue;
            auto lv = std::find_if(out.begin(), out.end(), [&](const LevelView& l) { return l.price == r.price; });
            if (lv == out.end()) out.push_back({ r.price, r.remaining, 1 });
            else { lv->quantity += r.remaining; ++lv->orders; }
        }
        std::sort(out.begin(), out.end(), [&](const LevelView& a, const LevelView& b) {
            return side == Side::Buy ? a.price > b.price : a.price < b.price;
        });
        return out;
    }

    std::size_t size() const { return book_.size(); }

private:
    struct Resting
    {
        Id          id;
        Side        side;
        Price       price;
        Quantity    remaining;
        std::uint64_t seq;
    };

    std::vector<Resting> book_;
    std::uint64_t        seq_{ 0 };

    std::vector<Resting>::iterator find(Id id)
    {
        return std::find_if(book_.begin(), book_.end(), [&](const Resting& r) { return r.id == id; });
    }
};

bool same_depth(const std::vector<LevelView>& a, const std::vector<LevelView>& b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].price != b[i].price || a[i].quantity != b[i].quantity || a[i].orders != b[i].orders)
            return false;
    return true;
}

template <typename Book>
class Harness
{
public:
    explicit Harness(unsigned seed) : rng_{ seed } {}

    void run(int steps)
    {
        for (int step = 0; step < steps; ++step)
        {
            SCOPED_TRACE(::testing::Message() << "step " << step);
            one_step();
            if (::testing::Test::HasFatalFailure()) return;

            if (step % 64 == 0)
            {
                ASSERT_TRUE(book_.validate());
                ASSERT_EQ(book_.order_count(), ref_.size());
                ASSERT_TRUE(same_depth(depth<Side::Buy>(book_), ref_.depth(Side::Buy)));
                ASSERT_TRUE(same_depth(depth<Side::Sell>(book_), ref_.depth(Side::Sell)));
            }
        }
        ASSERT_TRUE(book_.validate());
    }

private:
    Book          book_ = make_book<Book>();
    ReferenceBook ref_;
    std::mt19937  rng_;

    std::unordered_map<Id, OrderHandle> handle_of_;
    std::unordered_map<std::uint64_t, Id> id_of_; // handle bits -> id
    std::vector<Id>                     issued_;
    Id                                  next_id_{ 1 };

    int uniform(int lo, int hi) { return std::uniform_int_distribution<int>{ lo, hi }(rng_); }

    Price    price() { return uniform(95, 105); }
    Quantity qty(int hi = 20) { return static_cast<Quantity>(uniform(1, hi)); }
    Side     side() { return uniform(0, 1) ? Side::Buy : Side::Sell; }

    Id any_issued() { return issued_[static_cast<std::size_t>(uniform(0, static_cast<int>(issued_.size()) - 1))]; }

    void one_step()
    {
        const int roll = issued_.empty() ? 0 : uniform(0, 99);

        if (roll >= 46 && roll < 50)
        {
            guessed_handle();
        }
        else if (roll < 50)
        {
            OrderRequest req{ .side = side(), .price = price(), .quantity = qty() };
            const int    kind = uniform(0, 99);
            if (kind < 8) req.type = OrderType::Market;
            if (kind % 10 == 1) req.tif = TimeInForce::IOC;
            if (kind % 10 == 2) req.tif = TimeInForce::FOK;
            if (kind == 99) req.quantity = 0;
            compare_submit(req);
        }
        else if (roll < 75)
        {
            const Id id = any_issued();
            ASSERT_EQ(book_.cancel(handle_of_.at(id)), ref_.cancel(id));
        }
        else if (roll < 87)
        {
            const Id       id = any_issued();
            const Quantity by = qty(25);
            ASSERT_EQ(book_.reduce(handle_of_.at(id), by), ref_.reduce(id, by));
        }
        else
        {
            const Id       id = any_issued();
            const Price    p  = uniform(0, 3) == 0 ? book_.find(handle_of_.at(id)).value_or(OrderView{}).price : price();
            const Quantity q  = static_cast<Quantity>(uniform(0, 25));

            TradeLog   log;
            const auto got    = book_.modify(handle_of_.at(id), p, q, log);
            const Id   new_id = next_id_;
            const auto want   = ref_.modify(id, p, q, new_id);

            if (got.resting_handle && *got.resting_handle != handle_of_.at(id))
                register_new(*got.resting_handle);
            check(got, log, want, new_id);
        }
    }

    // a real handle's slot with its generation nudged by -2..+2. a guess that
    // equals a handle the book gave us (current or long dead) is a legal
    // request and goes to both books; any other guess names no order, so the
    // book must refuse it and change nothing.
    void guessed_handle()
    {
        const OrderHandle real = handle_of_.at(any_issued());
        const OrderHandle guess{ real.index, real.generation + static_cast<Generation>(uniform(-2, 2)) };
        const bool        cancel = uniform(0, 1) == 0;

        if (const auto it = id_of_.find(guess.bits()); it != id_of_.end())
        {
            if (cancel)
                ASSERT_EQ(book_.cancel(guess), ref_.cancel(it->second));
            else
                ASSERT_EQ(book_.reduce(guess, 1), ref_.reduce(it->second, 1));
            return;
        }

        ASSERT_FALSE(book_.find(guess));
        if (cancel)
            ASSERT_FALSE(book_.cancel(guess));
        else
            ASSERT_FALSE(book_.reduce(guess, 1));
        ASSERT_EQ(book_.modify(guess, price(), qty()).status, SubmitStatus::RejectedUnknownOrder);
    }

    void compare_submit(const OrderRequest& req)
    {
        TradeLog   log;
        const auto got    = book_.submit(req, log);
        const Id   new_id = next_id_;
        const auto want   = ref_.submit(req, new_id);
        if (got.resting_handle) register_new(*got.resting_handle);
        check(got, log, want, new_id);
    }

    void register_new(OrderHandle h)
    {
        const Id id = next_id_++;
        handle_of_[id]     = h;
        id_of_[h.bits()]   = id;
        issued_.push_back(id);
    }

    void check(const SubmitResult& got, const TradeLog& log, const Outcome& want, Id new_id)
    {
        ASSERT_EQ(got.status, want.status);
        ASSERT_EQ(got.filled_quantity, want.filled);
        ASSERT_EQ(got.resting_handle.has_value(), want.rested.has_value());
        if (want.rested)
        {
            // either a new order (new_id) or an in-place modify (same id)
            ASSERT_TRUE(*want.rested == new_id || handle_of_.at(*want.rested) == *got.resting_handle);
        }

        std::vector<Fill> fills;
        for (const Trade& t : log.trades)
        {
            const OrderHandle resting = t.aggressor == Side::Buy ? t.sell_order : t.buy_order;
            const OrderHandle aggr    = t.aggressor == Side::Buy ? t.buy_order : t.sell_order;
            ASSERT_EQ(aggr, OrderHandle{});
            fills.push_back({ id_of_.at(resting.bits()), t.price, t.quantity, t.aggressor });
        }
        ASSERT_EQ(fills, want.fills);
    }
};

} // namespace

template <typename Book>
class Differential : public ::testing::Test {};

TYPED_TEST_SUITE(Differential, BookTypes);

TYPED_TEST(Differential, RandomStreamsMatchReference)
{
    for (unsigned seed : { 1u, 2u, 3u, 42u, 1234u })
    {
        SCOPED_TRACE(::testing::Message() << "seed " << seed);
        Harness<TypeParam> h{ seed };
        h.run(40'000);
        if (::testing::Test::HasFatalFailure()) return;
    }
}
