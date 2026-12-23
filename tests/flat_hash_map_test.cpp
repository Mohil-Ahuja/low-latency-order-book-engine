//
// The order lookup table, against std::unordered_map, and over a long life.
//
#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <unordered_map>
#include <vector>

#include "lob/flat_hash_map.h"

using lob::OrderRefMap;

// Random inserts, overwrites and erases on a small key range, so that probe
// chains collide, wrap around the end of the table and get cut by erases.
TEST(OrderRefMap, MatchesTheStandardMap) {
  std::mt19937_64 rng(7);
  OrderRefMap map(8);
  std::unordered_map<std::uint64_t, std::uint32_t> truth;
  for (std::uint32_t n = 0; n < 2'000'000; ++n) {
    const std::uint64_t key = 1 + rng() % 600;
    if (rng() % 100 < 50) {
      map.insert(key, n);
      truth[key] = n;
    } else {
      ASSERT_EQ(map.erase(key), truth.erase(key) == 1) << "operation " << n;
    }
    ASSERT_EQ(map.size(), truth.size()) << "operation " << n;
    const std::uint64_t probe = 1 + rng() % 600;
    const auto it = truth.find(probe);
    ASSERT_EQ(map.find(probe), it == truth.end() ? OrderRefMap::kNotFound : it->second)
        << "operation " << n;
  }
}

// What a busy symbol does all day: millions of orders, few of them live at once.
// The table must size itself for the few.
TEST(OrderRefMap, StaysSmallWhenFewOrdersAreLive) {
  std::mt19937_64 rng(11);
  OrderRefMap map;
  std::vector<std::uint64_t> live;
  std::uint64_t next = 1;
  for (int n = 0; n < 3'000'000; ++n) {
    if (live.size() < 1000) {
      live.push_back(next);
      map.insert(next, 1);
      next += 1 + rng() % 50;
    } else {
      const std::size_t i = rng() % live.size();
      ASSERT_TRUE(map.erase(live[i]));
      live[i] = live.back();
      live.pop_back();
    }
  }
  for (const std::uint64_t ref : live) ASSERT_EQ(map.find(ref), 1u);
  EXPECT_LE(map.capacity(), 8192u);
}
