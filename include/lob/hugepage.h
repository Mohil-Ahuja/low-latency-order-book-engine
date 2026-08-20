#pragma once
//
// Transparent huge page backing for the large hot-path allocations.
//
// The ring buffer and the price level arrays are the two structures big enough
// for TLB coverage to matter. A 4 MB ring at 4 KB pages needs 1,024 TLB
// entries to be fully mapped; the L2 TLB on this class of CPU holds around
// 1,536 entries total, shared with everything else the process touches. At
// 2 MB pages the same ring needs two.
//
// Whether that translates into measurable latency is exactly the question
// experiment 9 exists to answer, and the answer is allowed to be "no".
//
// This is advisory. madvise(MADV_HUGEPAGE) asks the kernel to back a range
// with huge pages where it can; it does not guarantee it, and it does nothing
// at all when /sys/kernel/mm/transparent_hugepage/enabled is set to "never".
// The helper reports what it actually got rather than assuming.
//
#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>

namespace lob {

inline constexpr std::size_t kHugePageSize = 2 * 1024 * 1024;

// Asks the kernel to back [p, p + bytes) with huge pages.
//
// The range is expanded outward to 2 MB boundaries because madvise operates on
// whole pages: passing an unaligned range silently covers less than intended,
// which would make the experiment measure a partially-applied change.
inline bool advise_huge(void* p, std::size_t bytes) noexcept {
#if defined(MADV_HUGEPAGE) && LOB_HUGEPAGES
  auto addr = reinterpret_cast<std::uintptr_t>(p);
  const std::uintptr_t start = addr & ~(kHugePageSize - 1);
  const std::uintptr_t end =
      (addr + bytes + kHugePageSize - 1) & ~(kHugePageSize - 1);
  return ::madvise(reinterpret_cast<void*>(start),
                   static_cast<std::size_t>(end - start), MADV_HUGEPAGE) == 0;
#else
  (void)p;
  (void)bytes;
  return false;
#endif
}

// How many kilobytes of this process are actually backed by huge pages, read
// from /proc/self/smaps_rollup.
//
// Reported alongside the experiment because "we asked for huge pages" and "we
// got huge pages" are different statements, and only the second one supports a
// conclusion about them.
inline std::size_t anon_hugepage_kb() noexcept {
  std::ifstream f("/proc/self/smaps_rollup");
  if (!f) return 0;
  std::string key;
  while (f >> key) {
    if (key == "AnonHugePages:") {
      std::size_t kb = 0;
      f >> kb;
      return kb;
    }
    f.ignore(1024, '\n');
  }
  return 0;
}

}  // namespace lob
