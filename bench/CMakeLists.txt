# tsc_probe is the first thing to run on any new machine. It answers the
# question every later number depends on: can this CPU be timed at all?
add_executable(tsc_probe tsc_probe.cpp)
target_link_libraries(tsc_probe PRIVATE lob_core)

# Isolates the two book implementations from the network, so a disagreement on
# real data can be attributed to the books rather than to transport.
add_executable(replay_diff replay_diff.cpp)
target_link_libraries(replay_diff PRIVATE lob_core lob_paths)

# Times one book over a whole capture and reports how much memory it needed.
add_executable(replay_time replay_time.cpp)
target_link_libraries(replay_time PRIVATE lob_core lob_paths)
