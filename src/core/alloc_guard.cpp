//
// Global operator new/delete replacement for the no-allocation check.
//
// Lives in its own translation unit and only exists when LOB_ASSERT_NOALLOC is
// set, so the benchmark build links the platform allocator untouched. An
// instrumented allocator is not the allocator whose numbers we report.
//
#include "lob/alloc_guard.h"

#if LOB_ASSERT_NOALLOC

#include <cstdlib>
#include <new>

void* operator new(std::size_t bytes) {
  if (lob::allocguard::g_armed) lob::allocguard::violation(bytes);
  if (void* p = std::malloc(bytes ? bytes : 1)) return p;
  throw std::bad_alloc();
}

void* operator new[](std::size_t bytes) { return operator new(bytes); }

void* operator new(std::size_t bytes, const std::nothrow_t&) noexcept {
  if (lob::allocguard::g_armed) lob::allocguard::violation(bytes);
  return std::malloc(bytes ? bytes : 1);
}

void* operator new[](std::size_t bytes, const std::nothrow_t& tag) noexcept {
  return operator new(bytes, tag);
}

// Aligned forms, needed because the ring buffer's slots are over-aligned to a
// cache line and would otherwise route around the guard entirely.
void* operator new(std::size_t bytes, std::align_val_t alignment) {
  if (lob::allocguard::g_armed) lob::allocguard::violation(bytes);
  if (void* p = std::aligned_alloc(static_cast<std::size_t>(alignment),
                                   bytes ? bytes : static_cast<std::size_t>(alignment)))
    return p;
  throw std::bad_alloc();
}

void* operator new[](std::size_t bytes, std::align_val_t alignment) {
  return operator new(bytes, alignment);
}

void operator delete(void* p) noexcept { std::free(p); }
void operator delete[](void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t) noexcept { std::free(p); }
void operator delete(void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete[](void* p, std::size_t, std::align_val_t) noexcept { std::free(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { std::free(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { std::free(p); }

#endif  // LOB_ASSERT_NOALLOC
