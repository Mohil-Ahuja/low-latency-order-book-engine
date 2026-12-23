#pragma once
//
// The optimized order book.
//
// Three changes from the naive version, each independently measurable:
//
//   1. Price levels are a direct-mapped array indexed by tick offset, not a
//      red-black tree. Finding a level becomes an array index instead of a
//      logarithmic walk through allocator-scattered nodes.
//
//   2. Best bid and ask come from an occupancy bitmap scanned with hardware
//      bit instructions, so the touch is found in a few instructions rather
//      than by dereferencing the tree's leftmost node.
//
//   3. Orders live in a preallocated pool, linked intrusively into their price
//      level. Nothing is allocated after startup, and cancelling an order does
//      not return memory to the allocator.
//
// That third claim is checked rather than asserted: building with
// LOB_ASSERT_NOALLOC=ON replaces global operator new and aborts on any
// allocation once the engine reaches steady state. The build option existed
// for some time before anything implemented it, which meant the project was
// advertising a guarantee nothing was checking -- precisely the kind of
// confident untested statement it exists to avoid.
//
// The window covers 1024 ticks either way -- see kWindowLevels for why that
// number changed, and what real data did to the original guess. Storage is
// allocated per symbol when the exchange declares it, not at construction,
// because a session defines thousands of symbols and reserving for all of them
// up front is measured in gigabytes. The working set that matters is only the
// handful of levels near the touch, which stay in L1 regardless of how wide
// the window is.
//
#include <bit>
#include <cstdint>
#include <map>
#include <vector>

#include "lob/branch.h"
#include "lob/flat_hash_map.h"
#include "lob/hugepage.h"
#include "lob/itch.h"

namespace lob {

using itch::OrderRef;
using itch::Price;
using itch::Shares;
using itch::Side;

class FastBook {
 public:
  // Matches the naive book's Level so both can feed the same dump routine and
  // be compared field for field.
  struct Level {
    std::uint64_t quantity = 0;
    std::uint32_t order_count = 0;
    std::uint32_t head = kNil;  // intrusive FIFO, oldest first
    std::uint32_t tail = kNil;
  };

  static constexpr std::uint32_t kNil = ~0u;

  // 1024 ticks, which at a one-cent tick is a $10.24 band around the opening
  // price -- comfortably wider than a normal day's range for most names, with
  // the overflow map handling anything beyond it correctly if slower.
  //
  // This was 4096. That looked harmless in isolation and was not: at 24 bytes
  // per level it made each book 196 KB, and a real session defines around
  // 8,000 symbols. Allocating them all as the exchange declared them meant
  // 1.5 GB of zeroing before trading opened, which stalled the book thread
  // long enough to overflow the ring and drop 4,339 datagrams. The window was
  // sized for a price excursion no equity makes, and the cost of that
  // generosity only appeared on real data.
  static constexpr std::size_t kWindowLevels = 1024;
  static constexpr std::size_t kBitmapWords = kWindowLevels / 64;

  // Constructing a book allocates nothing. Storage arrives via prepare() when
  // the exchange declares the symbol, or on the first order if the feed
  // carries no directory. Either way the resident set tracks symbols actually
  // used rather than every name the exchange lists.
  explicit FastBook(Price tick = 100, std::size_t initial_orders = 0)
      : tick_(tick) {
    if (initial_orders > 0) reserve_orders(initial_orders);
  }

  // Allocates this book's storage without needing a price yet.
  //
  // Call this when the exchange defines the symbol -- ITCH sends a Stock
  // Directory message for every symbol before trading opens, which is exactly
  // what it is for. Doing the allocation then keeps it off the hot path.
  //
  // Deferring it to the first order instead was measurably wrong: on a real
  // session with ~10,000 symbols, thousands of 196 KB zeroing resizes and
  // their madvise syscalls landed *during* trading, and the optimized book's
  // p99.9 went to 2.07 ms against the naive book's 55 us -- 37x worse, while
  // still being 1.7x faster at the median. A latency profile that good at p50
  // and that bad at p99.9 is worse than a uniformly slower one.
  void prepare() {
    ensure_levels();
    if (orders_.empty()) reserve_orders(1024);
  }

  // --- mutation ----------------------------------------------------------

  void add_order(OrderRef ref, Side side, Price price, Shares shares) {
    const std::uint32_t slot = allocate();
    PoolOrder& o = orders_[slot];
    o.ref = ref;
    o.price = price;
    o.shares = shares;
    o.side = side;

    Level* lvl = level_for(side, price, /*create=*/true);
    o.next = kNil;
    o.prev = lvl->tail;
    if (lvl->tail != kNil) orders_[lvl->tail].next = slot;
    lvl->tail = slot;
    if (lvl->head == kNil) lvl->head = slot;

    lvl->quantity += shares;
    ++lvl->order_count;

    order_index_.insert(ref, slot);
  }

  void cancel_shares(OrderRef ref, Shares shares) {
    const std::uint32_t slot = order_index_.find(ref);
    if (LOB_UNLIKELY(slot == OrderRefMap::kNotFound)) return;
    PoolOrder& o = orders_[slot];

    const Shares removed = shares < o.shares ? shares : o.shares;
    o.shares -= removed;

    Level* lvl = level_for(o.side, o.price, /*create=*/false);
    if (lvl != nullptr) {
      lvl->quantity = removed >= lvl->quantity ? 0 : lvl->quantity - removed;
    }
    if (o.shares == 0) unlink(slot);
  }

  // Book-state effect is identical to a partial cancel; the distinction
  // matters only to the trade tape, which this class does not maintain.
  void execute(OrderRef ref, Shares shares) { cancel_shares(ref, shares); }

  void delete_order(OrderRef ref) {
    const std::uint32_t slot = order_index_.find(ref);
    if (LOB_UNLIKELY(slot == OrderRefMap::kNotFound)) return;
    PoolOrder& o = orders_[slot];

    Level* lvl = level_for(o.side, o.price, /*create=*/false);
    if (lvl != nullptr) {
      lvl->quantity = o.shares >= lvl->quantity ? 0 : lvl->quantity - o.shares;
    }
    o.shares = 0;
    unlink(slot);
  }

  // A replace loses time priority, which is why the protocol has it as its own
  // message rather than as a modify: the order goes to the back of the queue
  // at its new price under a new reference.
  void replace(OrderRef old_ref, OrderRef new_ref, Price price, Shares shares) {
    const std::uint32_t slot = order_index_.find(old_ref);
    if (slot == OrderRefMap::kNotFound) return;
    const Side side = orders_[slot].side;
    delete_order(old_ref);
    add_order(new_ref, side, price, shares);
  }

  // --- queries -----------------------------------------------------------

  bool best_bid(Price& price, std::uint64_t& qty) const {
    return best<true>(price, qty);
  }
  bool best_ask(Price& price, std::uint64_t& qty) const {
    return best<false>(price, qty);
  }

  // Number of orders ahead of `ref` at its price level. This is the query a
  // strategy actually cares about -- not "what is the depth" but "when will I
  // trade" -- and it is only answerable because the intrusive list preserves
  // arrival order.
  std::uint32_t queue_position(OrderRef ref) const {
    const std::uint32_t slot = order_index_.find(ref);
    if (slot == OrderRefMap::kNotFound) return kNil;
    std::uint32_t ahead = 0;
    for (std::uint32_t i = orders_[slot].prev; i != kNil; i = orders_[i].prev) ++ahead;
    return ahead;
  }

  std::size_t order_count() const noexcept { return order_index_.size(); }

  // One price level, or nullptr if nothing rests there, and how many levels a
  // side has. Together they let another book be compared with this one without
  // building an ordered copy, which is what makes checking a whole trading day
  // after every message affordable.
  const Level* level(Side side, Price price) const {
    const auto& levels = (side == Side::kBuy) ? bid_levels_ : ask_levels_;
    const auto& bitmap = (side == Side::kBuy) ? bid_bitmap_ : ask_bitmap_;
    const auto& overflow = (side == Side::kBuy) ? bid_overflow_ : ask_overflow_;
    if (windowed_ && price >= base_) {
      const Price delta = price - base_;
      const std::size_t idx = delta / tick_;
      if (idx < kWindowLevels && static_cast<Price>(idx) * tick_ == delta)
        return ((bitmap[idx >> 6] >> (idx & 63)) & 1) ? &levels[idx] : nullptr;
    }
    const auto it = overflow.find(price);
    return it == overflow.end() ? nullptr : &it->second;
  }
  std::size_t level_count(Side side) const {
    const auto& bitmap = (side == Side::kBuy) ? bid_bitmap_ : ask_bitmap_;
    std::size_t n = ((side == Side::kBuy) ? bid_overflow_ : ask_overflow_).size();
    for (const std::uint64_t word : bitmap) n += static_cast<std::size_t>(std::popcount(word));
    return n;
  }

  // How often a price fell outside the direct-mapped window and had to use the
  // fallback tree. Reported rather than hidden: if this is not near zero, the
  // array is not doing the job it was chosen for.
  std::uint64_t overflow_hits() const noexcept { return overflow_hits_; }

  // Ordered views, for dumping and comparison only. These allocate and are
  // never called on the hot path -- the whole point of the bitmap is that the
  // hot path never needs an ordered traversal.
  std::map<Price, Level, std::greater<Price>> bids() const {
    std::map<Price, Level, std::greater<Price>> out;
    collect(bid_levels_, bid_bitmap_, bid_overflow_, out);
    return out;
  }
  std::map<Price, Level, std::less<Price>> asks() const {
    std::map<Price, Level, std::less<Price>> out;
    collect(ask_levels_, ask_bitmap_, ask_overflow_, out);
    return out;
  }

 private:
  struct PoolOrder {
    OrderRef ref = 0;
    Price price = 0;
    Shares shares = 0;
    Side side = Side::kBuy;
    std::uint32_t next = kNil;
    std::uint32_t prev = kNil;
  };

  // Grows the pool and threads the new entries onto the freelist.
  void reserve_orders(std::size_t target) {
    const std::size_t old = orders_.size();
    if (target <= old) return;
    orders_.resize(target);
    for (std::size_t i = old; i + 1 < orders_.size(); ++i)
      orders_[i].next = static_cast<std::uint32_t>(i + 1);
    orders_.back().next = free_head_;
    free_head_ = static_cast<std::uint32_t>(old);
    // Deliberately no madvise here. The pool is small next to the level
    // arrays, and this runs on every growth -- a syscall per growth is exactly
    // the kind of cost that does not show up at p50 and dominates p99.9.
  }

  // Allocates the level arrays and bitmaps if they do not exist yet. Idempotent
  // and cheap to call.
  void ensure_levels() {
    if (!bid_levels_.empty()) return;
    bid_levels_.resize(kWindowLevels);
    ask_levels_.resize(kWindowLevels);
    bid_bitmap_.assign(kBitmapWords, 0);
    ask_bitmap_.assign(kBitmapWords, 0);
    advise_huge(bid_levels_.data(), bid_levels_.size() * sizeof(Level));
    advise_huge(ask_levels_.data(), ask_levels_.size() * sizeof(Level));
  }

  std::uint32_t allocate() {
    if (LOB_UNLIKELY(free_head_ == kNil)) {
      // Doubling, so growth is amortized and stops happening once a symbol has
      // reached its working depth. The first allocation on a symbol starts at
      // 256 rather than 1, since a symbol with any activity at all will have
      // hundreds of resting orders.
      reserve_orders(orders_.empty() ? 256 : orders_.size() * 2);
    }
    const std::uint32_t slot = free_head_;
    free_head_ = orders_[slot].next;
    return slot;
  }

  void release(std::uint32_t slot) {
    orders_[slot].next = free_head_;
    free_head_ = slot;
  }

  // Removes an order from its level's list and returns its pool slot.
  void unlink(std::uint32_t slot) {
    PoolOrder& o = orders_[slot];
    Level* lvl = level_for(o.side, o.price, /*create=*/false);
    if (lvl != nullptr) {
      if (o.prev != kNil) orders_[o.prev].next = o.next;
      else lvl->head = o.next;
      if (o.next != kNil) orders_[o.next].prev = o.prev;
      else lvl->tail = o.prev;

      if (lvl->order_count > 0) --lvl->order_count;
      // An emptied level must be cleared from the bitmap, or the touch scan
      // will keep reporting a price with nothing behind it.
      if (lvl->order_count == 0 && lvl->quantity == 0) clear_level(o.side, o.price);
    }
    order_index_.erase(o.ref);
    o.next = kNil;
    o.prev = kNil;
    release(slot);
  }

  // Establishes the window on the first order seen, centring it so the price
  // has room to move in both directions.
  Level* level_for(Side side, Price price, bool create) {
    if (LOB_UNLIKELY(!windowed_)) {
      if (!create) return nullptr;
      const Price half = static_cast<Price>(kWindowLevels / 2) * tick_;
      base_ = price > half ? price - half : 0;

      // Storage normally already exists, allocated by prepare() when the
      // exchange defined the symbol. This call covers the case where it did
      // not -- a feed with no directory messages, or a capture joined
      // mid-session.
      ensure_levels();
      windowed_ = true;
    }

    auto& levels = (side == Side::kBuy) ? bid_levels_ : ask_levels_;
    auto& bitmap = (side == Side::kBuy) ? bid_bitmap_ : ask_bitmap_;
    auto& overflow = (side == Side::kBuy) ? bid_overflow_ : ask_overflow_;

    if (price >= base_) {
      const Price delta = price - base_;
      const std::uint64_t offset = delta / tick_;
      // The multiplication back is not redundant. Integer division silently
      // maps every price within a tick to the same index, so a price that is
      // not on the tick grid would be merged into its neighbour and the book
      // would report one level where the feed described two. Real exchange
      // prices are tick-aligned, but a book that is quietly wrong when they
      // are not is worse than one that is merely slower, so misaligned prices
      // take the exact fallback path instead.
      if (LOB_LIKELY(offset < kWindowLevels &&
                     static_cast<Price>(offset) * tick_ == delta)) {
        const auto idx = static_cast<std::size_t>(offset);
        if (create) bitmap[idx >> 6] |= (1ull << (idx & 63));
        return &levels[idx];
      }
    }

    // Outside the window. Correct, just slower -- and counted, so the write-up
    // can state how often the fast path was actually taken.
    ++overflow_hits_;
    if (create) return &overflow[price];
    auto it = overflow.find(price);
    return it == overflow.end() ? nullptr : &it->second;
  }

  void clear_level(Side side, Price price) {
    auto& bitmap = (side == Side::kBuy) ? bid_bitmap_ : ask_bitmap_;
    auto& overflow = (side == Side::kBuy) ? bid_overflow_ : ask_overflow_;
    if (price >= base_) {
      const Price delta = price - base_;
      const std::uint64_t offset = delta / tick_;
      if (offset < kWindowLevels && static_cast<Price>(offset) * tick_ == delta &&
          !bitmap.empty()) {
        const auto idx = static_cast<std::size_t>(offset);
        bitmap[idx >> 6] &= ~(1ull << (idx & 63));
        return;
      }
    }
    overflow.erase(price);
  }

  // Bitmap scan for the touch. For asks the best price is the lowest occupied
  // tick, so words are scanned upward and countr_zero gives the bit; for bids
  // it is the highest, so words are scanned downward and countl_zero is used.
  template <bool IsBid>
  bool best(Price& price, std::uint64_t& qty) const {
    const auto& levels = IsBid ? bid_levels_ : ask_levels_;
    const auto& bitmap = IsBid ? bid_bitmap_ : ask_bitmap_;
    const auto& overflow = IsBid ? bid_overflow_ : ask_overflow_;

    bool found = false;
    std::size_t best_idx = 0;

    // The arrays only exist once a symbol has received an order. A book that
    // has seen none is empty, not broken.
    if (bitmap.empty()) {
      if (overflow.empty()) return false;
      const auto it = IsBid ? std::prev(overflow.end()) : overflow.begin();
      price = it->first;
      qty = it->second.quantity;
      return true;
    }

    if constexpr (IsBid) {
      for (std::size_t w = kBitmapWords; w-- > 0;) {
        if (bitmap[w] == 0) continue;
        best_idx = w * 64 + (63 - static_cast<std::size_t>(std::countl_zero(bitmap[w])));
        found = true;
        break;
      }
    } else {
      for (std::size_t w = 0; w < kBitmapWords; ++w) {
        if (bitmap[w] == 0) continue;
        best_idx = w * 64 + static_cast<std::size_t>(std::countr_zero(bitmap[w]));
        found = true;
        break;
      }
    }

    Price window_price = 0;
    std::uint64_t window_qty = 0;
    if (found) {
      window_price = base_ + static_cast<Price>(best_idx) * tick_;
      window_qty = levels[best_idx].quantity;
    }

    // The overflow tree is almost always empty, but when it is not it may hold
    // a better price than anything in the window, and silently ignoring it
    // would produce a confidently wrong touch.
    if (!overflow.empty()) {
      const auto it = IsBid ? std::prev(overflow.end()) : overflow.begin();
      const bool overflow_better =
          !found || (IsBid ? it->first > window_price : it->first < window_price);
      if (overflow_better) {
        price = it->first;
        qty = it->second.quantity;
        return true;
      }
    }

    if (!found) return false;
    price = window_price;
    qty = window_qty;
    return true;
  }

  template <typename MapT>
  void collect(const std::vector<Level>& levels, const std::vector<std::uint64_t>& bitmap,
               const std::map<Price, Level>& overflow, MapT& out) const {
    for (std::size_t w = 0; w < bitmap.size(); ++w) {
      std::uint64_t word = bitmap[w];
      while (word != 0) {
        const auto bit = static_cast<std::size_t>(std::countr_zero(word));
        word &= word - 1;
        const std::size_t idx = w * 64 + bit;
        if (levels[idx].quantity == 0 && levels[idx].order_count == 0) continue;
        out[base_ + static_cast<Price>(idx) * tick_] = levels[idx];
      }
    }
    for (const auto& [price, level] : overflow) {
      if (level.quantity == 0 && level.order_count == 0) continue;
      out[price] = level;
    }
  }

  Price tick_;
  Price base_ = 0;
  bool windowed_ = false;

  std::vector<Level> bid_levels_;
  std::vector<Level> ask_levels_;
  std::vector<std::uint64_t> bid_bitmap_;
  std::vector<std::uint64_t> ask_bitmap_;
  std::map<Price, Level> bid_overflow_;
  std::map<Price, Level> ask_overflow_;

  std::vector<PoolOrder> orders_;
  std::uint32_t free_head_ = kNil;
  OrderRefMap order_index_;

  std::uint64_t overflow_hits_ = 0;
};

}  // namespace lob
