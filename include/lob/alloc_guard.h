#pragma once
//
// Proves the hot path does not allocate.
//
// "No allocation after startup" is the kind of claim that is easy to make,
// easy to believe, and easy to be wrong about -- a std::string built for a log
// line, a vector that outgrows its reserve, a lambda captured into a
// std::function. Any of these will allocate, and none will show up as anything
// but an occasional unexplained spike in the p99.9.
//
// So the claim is checked rather than asserted. Build with
// LOB_ASSERT_NOALLOC=ON, call arm() once the engine reaches steady state, and
// any allocation from that point aborts with a backtrace-friendly message.
//
// Deliberately not enabled in the benchmark build: replacing the allocator
// changes its behaviour, and measuring a build whose allocator is instrumented
// would not be measuring the build whose numbers are reported.
//
#include <cstddef>
#include <cstdio>
#include <cstdlib>

namespace lob::allocguard {

#if LOB_ASSERT_NOALLOC

// Not atomic: the guard is armed before the hot threads start doing work, and
// an atomic here would itself perturb what is being measured.
inline bool g_armed = false;
inline std::size_t g_allocations_before_arming = 0;

inline void arm() noexcept { g_armed = true; }
inline void disarm() noexcept { g_armed = false; }
inline bool armed() noexcept { return g_armed; }

[[noreturn]] inline void violation(std::size_t bytes) noexcept {
  std::fprintf(stderr,
               "\n*** allocation of %zu bytes on the hot path ***\n"
               "The engine claims to allocate nothing after startup. It just\n"
               "did. Run under a debugger and break on operator new to find\n"
               "the caller.\n",
               bytes);
  std::abort();
}

// A scoped exemption, for the places where allocation is legitimate after
// arming -- writing results at shutdown, for instance.
class Permit {
 public:
  Permit() noexcept : was_armed_(g_armed) { g_armed = false; }
  ~Permit() noexcept { g_armed = was_armed_; }
  Permit(const Permit&) = delete;
  Permit& operator=(const Permit&) = delete;

 private:
  bool was_armed_;
};

#else

// Compiled out entirely in normal builds: no branch, no symbol, no cost.
inline void arm() noexcept {}
inline void disarm() noexcept {}
inline bool armed() noexcept { return false; }

class Permit {
 public:
  Permit() noexcept = default;
};

#endif

}  // namespace lob::allocguard
