#pragma once
//
// Branch prediction hints, behind a switch so their value can be measured
// rather than assumed.
//
// This is experiment 8. The expectation going in is that it will measure
// nothing: the branches below are all highly predictable, and a modern
// out-of-order core's predictor learns them within a few thousand iterations
// regardless of what the source says. Static hints matter mainly for code
// layout -- keeping the cold path out of the instruction cache line the hot
// path is using -- and that effect is small when the hot loop already fits.
//
// It is worth running anyway, for two reasons. The prediction is recorded
// before the measurement rather than after, which is the only way a negative
// result means anything. And "we hinted the branches" is the kind of claim
// that gets made in performance write-ups without evidence, which is precisely
// the habit this project exists to avoid.
//
// Build with -DLOB_BRANCH_HINTS=0 to compile the hints out entirely.
//
#ifndef LOB_BRANCH_HINTS
#define LOB_BRANCH_HINTS 1
#endif

#if LOB_BRANCH_HINTS
#define LOB_LIKELY(x) __builtin_expect(!!(x), 1)
#define LOB_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define LOB_LIKELY(x) (x)
#define LOB_UNLIKELY(x) (x)
#endif
