# tsc_probe is the first thing to run on any new machine. It answers the
# question every later number depends on: can this CPU be timed at all?
add_executable(tsc_probe tsc_probe.cpp)
target_link_libraries(tsc_probe PRIVATE lob_core)
