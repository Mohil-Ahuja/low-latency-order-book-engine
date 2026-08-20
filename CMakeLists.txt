cmake_minimum_required(VERSION 3.20)
project(lob_engine LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)  # std::byteswap, needed by the ITCH decoder
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT UNIX)
  message(FATAL_ERROR
    "This project targets Linux. The hot path uses sched_setaffinity, recvmmsg, "
    "io_uring and AF_XDP, none of which have Windows equivalents. Build under WSL2.")
endif()

# ---------------------------------------------------------------------------
# Options. Each maps to an experiment in docs/writeup.md; defaults are the
# tuned configuration, and turning one off reproduces the corresponding
# "before" measurement.
# ---------------------------------------------------------------------------
option(LOB_NATIVE_ARCH   "Compile with -march=native"                  ON)
option(LOB_LTO           "Link-time optimization in Release"           ON)
option(LOB_HUGEPAGES     "Back the arena with 2MB huge pages"          ON)
option(LOB_ASSERT_NOALLOC "Trap heap allocation on the hot path"       OFF)
option(LOB_BUILD_TESTS   "Build unit and differential-fuzz tests"      ON)
option(LOB_BUILD_BENCH   "Build benchmark harnesses"                   ON)

add_library(lob_flags INTERFACE)
target_compile_options(lob_flags INTERFACE
  -Wall -Wextra -Wpedantic -Wshadow -Wconversion
  $<$<CONFIG:Release,RelWithDebInfo>:-fno-omit-frame-pointer>)
if(LOB_NATIVE_ARCH)
  target_compile_options(lob_flags INTERFACE -march=native -mtune=native)
endif()

if(LOB_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT lob_ipo_ok OUTPUT lob_ipo_msg)
  if(lob_ipo_ok)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
  else()
    message(WARNING "LTO requested but unsupported: ${lob_ipo_msg}")
  endif()
endif()

# Keep frame pointers in optimized builds: `perf` call graphs are part of the
# deliverable, and losing them makes the cache-miss attribution unreadable.

add_library(lob INTERFACE)
target_include_directories(lob INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(lob INTERFACE lob_flags)
target_compile_definitions(lob INTERFACE
  $<$<BOOL:${LOB_HUGEPAGES}>:LOB_HUGEPAGES=1>
  $<$<BOOL:${LOB_ASSERT_NOALLOC}>:LOB_ASSERT_NOALLOC=1>)

find_package(Threads REQUIRED)
target_link_libraries(lob INTERFACE Threads::Threads)

add_subdirectory(src)
if(LOB_BUILD_BENCH)
  add_subdirectory(bench)
endif()
if(LOB_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
