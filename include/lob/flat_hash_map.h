#pragma once
//
// Open-addressing hash map from 64-bit order reference to a 32-bit pool slot.
//
// This replaces std::unordered_map, which is required by the standard to be a
// chained map: every lookup dereferences a bucket pointer and then walks a
// linked list whose nodes the allocator scattered across the heap. On the
// cancel path that is two or three dependent cache misses before the order is
// even found, and cancels are the majority of exchange traffic.
//
// Here the whole table is one contiguous array. A hit costs one cache line in
// the common case, and probing stays inside that line for the first several
// steps.
//
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lob {

class OrderRefMap {
 public:
  // Reserved key meaning "never used". Real ITCH order references start at 1,
  // so zero is safe as a sentinel and lets an empty slot be recognised without
  // a parallel array of flags.
  static constexpr std::uint64_t kEmpty = 0;
  // Reserved key meaning "erased". Linear probing cannot simply blank a slot:
  // doing so would break the probe chain of any key that collided with it and
  // was placed further along.
  static constexpr std::uint64_t kTombstone = ~0ull;
  static constexpr std::uint32_t kNotFound = ~0u;

  // Starts small and grows. The default used to be 65,536 entries, which is
  // fine for one book and catastrophic for ten thousand of them: a real
  // session's stock locate values run into the thousands, and reserving
  // 768 KB per symbol up front costs gigabytes for symbols that never
  // receive an order.
  explicit OrderRefMap(std::size_t initial_capacity = 64) {
    capacity_ = std::bit_ceil(initial_capacity);
    keys_.assign(capacity_, kEmpty);
    values_.assign(capacity_, 0);
  }

  // Fibonacci hashing. Order references from a real feed are sequential, and
  // sequential keys through a modulo-power-of-two table collide in long runs;
  // multiplying by 2^64/phi scrambles the low bits that the mask actually
  // looks at.
  static std::size_t hash(std::uint64_t key) noexcept {
    return static_cast<std::size_t>(key * 0x9E37'79B9'7F4A'7C15ull);
  }

  void insert(std::uint64_t key, std::uint32_t value) {
    if ((used_ + 1) * 10 >= capacity_ * 7) grow();  // keep load factor under 0.7

    std::size_t i = hash(key) & (capacity_ - 1);
    std::size_t first_tombstone = kNotFound;
    while (true) {
      const std::uint64_t k = keys_[i];
      if (k == kEmpty) {
        // Reuse an earlier tombstone if one was passed, so erase/insert cycles
        // do not steadily fill the table with dead slots.
        const std::size_t target = (first_tombstone != kNotFound) ? first_tombstone : i;
        if (first_tombstone == kNotFound) ++used_;
        keys_[target] = key;
        values_[target] = value;
        ++size_;
        return;
      }
      if (k == kTombstone) {
        if (first_tombstone == kNotFound) first_tombstone = i;
      } else if (k == key) {
        values_[i] = value;  // replace
        return;
      }
      i = (i + 1) & (capacity_ - 1);
    }
  }

  std::uint32_t find(std::uint64_t key) const noexcept {
    std::size_t i = hash(key) & (capacity_ - 1);
    while (true) {
      const std::uint64_t k = keys_[i];
      if (k == key) return values_[i];
      if (k == kEmpty) return kNotFound;
      i = (i + 1) & (capacity_ - 1);
    }
  }

  bool erase(std::uint64_t key) noexcept {
    std::size_t i = hash(key) & (capacity_ - 1);
    while (true) {
      const std::uint64_t k = keys_[i];
      if (k == key) {
        --size_;
        const std::size_t mask = capacity_ - 1;
        if (keys_[(i + 1) & mask] != kEmpty) {
          keys_[i] = kTombstone;
          return true;
        }
        // No probe continues past this slot, so it can be blanked, and so can
        // any tombstones that led up to it. Most erases end here.
        do {
          keys_[i] = kEmpty;
          --used_;
          i = (i - 1) & mask;
        } while (keys_[i] == kTombstone);
        return true;
      }
      if (k == kEmpty) return false;
      i = (i + 1) & (capacity_ - 1);
    }
  }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return capacity_; }

  void clear() {
    keys_.assign(capacity_, kEmpty);
    values_.assign(capacity_, 0);
    size_ = 0;
    used_ = 0;
  }

 private:
  // Makes room by doubling, or by only clearing out tombstones when those are
  // what filled the table. Doubling every time made the table grow with every
  // order a symbol had ever had, rather than with the orders still live.
  void grow() {
    const std::size_t old_capacity = capacity_;
    std::vector<std::uint64_t> old_keys = std::move(keys_);
    std::vector<std::uint32_t> old_values = std::move(values_);

    if (size_ * 10 >= capacity_ * 3) capacity_ *= 2;
    keys_.assign(capacity_, kEmpty);
    values_.assign(capacity_, 0);
    size_ = 0;
    used_ = 0;

    for (std::size_t i = 0; i < old_capacity; ++i) {
      if (old_keys[i] != kEmpty && old_keys[i] != kTombstone)
        insert(old_keys[i], old_values[i]);
    }
  }

  std::vector<std::uint64_t> keys_;
  std::vector<std::uint32_t> values_;
  std::size_t capacity_ = 0;
  std::size_t size_ = 0;  // live entries
  std::size_t used_ = 0;  // live entries plus tombstones
};

}  // namespace lob
