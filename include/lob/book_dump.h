#pragma once
//
// Canonical text serialization of a book's state.
//
// The simulator dumps its ground-truth book and the engine dumps its
// reconstruction through this same function, so the two files can be compared
// byte for byte. Sharing the formatting code is deliberate: two independent
// formatters would eventually disagree about spacing or ordering and produce a
// diff that looks like a reconstruction bug.
//
#include <cstdio>
#include <string>

namespace lob {

// Requires a book exposing bids() and asks() as ordered maps of
// price -> level, where level has .quantity and .order_count. Both the naive
// and optimized books satisfy this.
template <typename BookT>
void dump_book(std::FILE* out, const std::string& symbol, const BookT& book) {
  std::fprintf(out, "SYMBOL %s\n", symbol.c_str());
  // Bids descend, asks ascend: each map already iterates in its side's
  // priority order, best first.
  for (const auto& [price, level] : book.bids()) {
    if (level.quantity == 0) continue;
    std::fprintf(out, "  B %10u %12llu %6u\n", price,
                 static_cast<unsigned long long>(level.quantity), level.order_count);
  }
  for (const auto& [price, level] : book.asks()) {
    if (level.quantity == 0) continue;
    std::fprintf(out, "  A %10u %12llu %6u\n", price,
                 static_cast<unsigned long long>(level.quantity), level.order_count);
  }
}

}  // namespace lob
