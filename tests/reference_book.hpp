#pragma once

// a deliberately dumb order book: one flat vector, linear scans, no
// cleverness, and the matching rules written out as directly as possible. the
// differential test and the fuzzer drive it and the real book with the same
// commands and require the same results, so it is the definition of correct
// behaviour that the fast book is checked against. keep it simple rather than
// fast: a bug shared by both books is invisible.

#include "lob/order_book.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace lob::test {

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

inline bool same_depth(const std::vector<LevelView>& a, const std::vector<LevelView>& b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].price != b[i].price || a[i].quantity != b[i].quantity || a[i].orders != b[i].orders)
            return false;
    return true;
}

} // namespace lob::test
