#pragma once
//
// The deliberately naive order book. This is the "before" in every before/after
// comparison, and it is written the way most people write an order book the
// first time -- std::map keyed by price, std::unordered_map for order lookup,
// a heap allocation per order.
//
// It is not a straw man. It is correct, readable, and entirely reasonable
// code; that is the point. The optimized book has to beat something honest, or
// the comparison proves nothing.
//
// It has a second job that outlives the benchmark: it is the reference
// implementation in tests/differential_fuzz. Random message streams are
// applied to both books and their full state compared. The fast book's
// correctness rests on agreeing with this one, which is why this file stays in
// the tree permanently rather than being deleted after P4.
//
#include <cstdint>
#include <map>
#include <memory>
#include <unordered_map>

#include "lob/itch.h"

namespace lob::baseline {

using itch::OrderRef;
using itch::Price;
using itch::Shares;
using itch::Side;

struct Order {
  OrderRef ref;
  Price price;
  Shares shares;
  Side side;
};

// Aggregated resting quantity at one price.
struct Level {
  std::uint64_t quantity = 0;
  std::uint32_t order_count = 0;
};

class NaiveBook {
 public:
  // Bids descend (best = highest), asks ascend (best = lowest), so each side's
  // best price is begin() of its map. This is the obvious formulation, and the
  // red-black tree behind it is exactly what the optimized book replaces:
  // every insertion allocates a node, and every traversal chases pointers
  // through memory the allocator scattered.
  using BidLevels = std::map<Price, Level, std::greater<Price>>;
  using AskLevels = std::map<Price, Level, std::less<Price>>;

  // Present so the engine can call it uniformly on either book. The naive
  // implementation has no preallocated storage to warm -- std::map and
  // unordered_map allocate per node, on the hot path, which is the cost the
  // optimized book exists to remove.
  void prepare() {}

  void add_order(OrderRef ref, Side side, Price price, Shares shares) {
    auto order = std::make_unique<Order>(Order{ref, price, shares, side});
    apply_delta(side, price, static_cast<std::int64_t>(shares), +1);
    orders_[ref] = std::move(order);
  }

  // Partial cancel: reduce the resting quantity, leaving the order in place.
  void cancel_shares(OrderRef ref, Shares shares) {
    auto it = orders_.find(ref);
    if (it == orders_.end()) return;  // cancel for an order we never saw
    Order& o = *it->second;
    const Shares removed = shares < o.shares ? shares : o.shares;
    o.shares -= removed;
    // A partial cancel that happens to consume the whole order removes it from
    // the level, so the level's order count must drop with it. Omitting this
    // leaves levels permanently overstating how many orders rest at that price
    // -- and it is invisible to an end-to-end comparison in which both sides
    // run this same code, which is exactly why the optimized book is tested
    // differentially against it rather than only alongside it.
    const int count_delta = (o.shares == 0) ? -1 : 0;
    apply_delta(o.side, o.price, -static_cast<std::int64_t>(removed), count_delta);
    if (o.shares == 0) remove_order(it);
  }

  void delete_order(OrderRef ref) {
    auto it = orders_.find(ref);
    if (it == orders_.end()) return;
    Order& o = *it->second;
    apply_delta(o.side, o.price, -static_cast<std::int64_t>(o.shares), -1);
    remove_order(it);
  }

  // An execution consumes shares from the front of the queue at that price.
  // For book state the effect is identical to a cancel; the distinction
  // matters only to the trade tape.
  void execute(OrderRef ref, Shares shares) { cancel_shares(ref, shares); }

  // Replace is a delete plus an add under a new reference, and it loses time
  // priority -- which is precisely why it exists as its own message rather
  // than being expressed as a modify.
  void replace(OrderRef old_ref, OrderRef new_ref, Price price, Shares shares) {
    auto it = orders_.find(old_ref);
    if (it == orders_.end()) return;
    const Side side = it->second->side;
    delete_order(old_ref);
    add_order(new_ref, side, price, shares);
  }

  bool best_bid(Price& price, std::uint64_t& qty) const {
    if (bids_.empty()) return false;
    price = bids_.begin()->first;
    qty = bids_.begin()->second.quantity;
    return true;
  }

  bool best_ask(Price& price, std::uint64_t& qty) const {
    if (asks_.empty()) return false;
    price = asks_.begin()->first;
    qty = asks_.begin()->second.quantity;
    return true;
  }

  const BidLevels& bids() const noexcept { return bids_; }
  const AskLevels& asks() const noexcept { return asks_; }
  std::size_t order_count() const noexcept { return orders_.size(); }

  void clear() {
    bids_.clear();
    asks_.clear();
    orders_.clear();
  }

 private:
  void remove_order(std::unordered_map<OrderRef, std::unique_ptr<Order>>::iterator it) {
    orders_.erase(it);
  }

  void apply_delta(Side side, Price price, std::int64_t qty_delta, int count_delta) {
    if (side == Side::kBuy) {
      apply_to(bids_, price, qty_delta, count_delta);
    } else {
      apply_to(asks_, price, qty_delta, count_delta);
    }
  }

  template <typename MapT>
  static void apply_to(MapT& levels, Price price, std::int64_t qty_delta,
                       int count_delta) {
    auto it = levels.find(price);
    if (it == levels.end()) {
      if (qty_delta <= 0) return;  // nothing to reduce
      Level lvl;
      lvl.quantity = static_cast<std::uint64_t>(qty_delta);
      lvl.order_count = static_cast<std::uint32_t>(count_delta > 0 ? count_delta : 0);
      levels.emplace(price, lvl);
      return;
    }
    Level& lvl = it->second;
    if (qty_delta < 0) {
      const auto reduction = static_cast<std::uint64_t>(-qty_delta);
      lvl.quantity = reduction >= lvl.quantity ? 0 : lvl.quantity - reduction;
    } else {
      lvl.quantity += static_cast<std::uint64_t>(qty_delta);
    }
    if (count_delta < 0 && lvl.order_count > 0) --lvl.order_count;
    if (count_delta > 0) ++lvl.order_count;

    // An empty price level must disappear, not linger with zero quantity:
    // best_bid/best_ask read begin(), so a stale empty level at the touch
    // would report a price with no liquidity behind it.
    if (lvl.quantity == 0 && lvl.order_count == 0) levels.erase(it);
  }

  BidLevels bids_;
  AskLevels asks_;
  std::unordered_map<OrderRef, std::unique_ptr<Order>> orders_;
};

}  // namespace lob::baseline
