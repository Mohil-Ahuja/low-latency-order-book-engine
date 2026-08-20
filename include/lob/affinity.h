#pragma once
//
// Thread pinning and scheduling.
//
// Pinning matters here for two reasons beyond the usual cache-locality
// argument. First, a thread that migrates between cores drags its working set
// with it and pays for every line again. Second, and specific to this project:
// timestamps taken with rdtscp on two different cores cannot be compared with
// confidence, so a migration mid-measurement produces a latency sample that is
// simply wrong rather than merely slow.
//
#include <pthread.h>
#include <sched.h>

#include <string>
#include <thread>
#include <vector>

namespace lob::affinity {

inline unsigned core_count() noexcept {
  const unsigned n = std::thread::hardware_concurrency();
  return n ? n : 1;
}

// Restricts the calling thread to a single core. Returns false if the core
// does not exist or the call was refused.
inline bool pin_this_thread(unsigned core) noexcept {
  if (core >= core_count()) return false;
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(core, &set);
  return ::pthread_setaffinity_np(::pthread_self(), sizeof set, &set) == 0;
}

inline int current_core() noexcept { return ::sched_getcpu(); }

// Raises the calling thread to real-time FIFO scheduling so the kernel will
// not preempt it in favour of ordinary work.
//
// This routinely fails without CAP_SYS_NICE, and failure is not fatal: the
// engine runs correctly either way. It is reported rather than swallowed
// because it changes how the tail of the latency distribution should be read.
// Under SCHED_OTHER the p99.9 contains scheduler preemptions that have nothing
// to do with the code being measured.
inline bool request_realtime(int priority = 50) noexcept {
  sched_param param{};
  param.sched_priority = priority;
  return ::pthread_setschedparam(::pthread_self(), SCHED_FIFO, &param) == 0;
}

inline bool is_realtime() noexcept {
  int policy = 0;
  sched_param param{};
  if (::pthread_getschedparam(::pthread_self(), &policy, &param) != 0) return false;
  return policy == SCHED_FIFO || policy == SCHED_RR;
}

// Names the thread so it is identifiable in perf, top and gdb. Linux caps
// thread names at 15 characters plus a terminator, and silently fails on
// anything longer, so the name is truncated rather than dropped.
inline void name_this_thread(const std::string& name) noexcept {
  ::pthread_setname_np(::pthread_self(), name.substr(0, 15).c_str());
}

// Which cores this project's threads should use.
//
// The two hot threads are placed on distinct physical cores rather than on a
// hyperthread pair. Siblings share L1, L2 and execution ports, so co-locating
// a busy-polling reader with the book thread would have them fighting over the
// same resources -- the opposite of the isolation pinning is meant to provide.
// On a 6-core/12-thread part Linux numbers cores 0-5 as the physical cores and
// 6-11 as their siblings, so low even indices are a safe default.
struct Layout {
  unsigned rx_core = 2;
  unsigned book_core = 4;

  // Core 0 handles most interrupts and kernel housekeeping on a typical
  // system, so neither hot thread is placed there.
  static Layout for_machine() noexcept {
    Layout l;
    const unsigned n = core_count();
    if (n >= 6) {
      l.rx_core = 2;
      l.book_core = 4;
    } else if (n >= 3) {
      l.rx_core = 1;
      l.book_core = 2;
    } else {
      l.rx_core = 0;
      l.book_core = n > 1 ? 1 : 0;
    }
    return l;
  }
};

// Describes what the process actually managed to obtain, for the results
// header. Claims about pinning belong in output that can be checked, not in a
// README.
struct Status {
  bool pinned = false;
  int core = -1;
  bool realtime = false;
};

inline Status apply(unsigned core, const std::string& thread_name,
                    bool want_realtime = true) noexcept {
  name_this_thread(thread_name);
  Status s;
  s.pinned = pin_this_thread(core);
  s.realtime = want_realtime && request_realtime();
  s.core = current_core();
  return s;
}

}  // namespace lob::affinity
