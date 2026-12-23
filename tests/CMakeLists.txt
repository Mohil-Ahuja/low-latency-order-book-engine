find_package(GTest QUIET)

if(NOT GTest_FOUND)
  message(WARNING "GTest not found: unit tests will not be built. Install libgtest-dev.")
  return()
endif()

# compile_smoke exists to catch syntax and template errors in the header-only
# hot path, which is otherwise only instantiated where it happens to be used.
add_executable(compile_smoke compile_smoke.cpp)
target_link_libraries(compile_smoke PRIVATE lob_core GTest::gtest_main)
add_test(NAME compile_smoke COMMAND compile_smoke)

add_executable(itch_roundtrip itch_roundtrip.cpp)
target_link_libraries(itch_roundtrip PRIVATE lob_core GTest::gtest_main)
add_test(NAME itch_roundtrip COMMAND itch_roundtrip)

add_executable(ring_buffer_test ring_buffer_test.cpp)
target_link_libraries(ring_buffer_test PRIVATE lob_core GTest::gtest_main)
add_test(NAME ring_buffer COMMAND ring_buffer_test)

# The differential fuzz test is what establishes the optimized book's
# correctness. It shares no code with the implementation it validates.
add_executable(differential_fuzz differential_fuzz.cpp)
target_link_libraries(differential_fuzz PRIVATE lob_core GTest::gtest_main)
add_test(NAME differential_fuzz COMMAND differential_fuzz)

add_executable(flat_hash_map_test flat_hash_map_test.cpp)
target_link_libraries(flat_hash_map_test PRIVATE lob_core GTest::gtest_main)
add_test(NAME flat_hash_map COMMAND flat_hash_map_test)

add_executable(sequence_tracker_test sequence_tracker_test.cpp)
target_link_libraries(sequence_tracker_test PRIVATE lob_core GTest::gtest_main)
add_test(NAME sequence_tracker COMMAND sequence_tracker_test)

# The BinaryFILE reader, tested against a generated capture so it does not
# depend on a multi-gigabyte download being present.
add_executable(replay_test replay_test.cpp)
target_link_libraries(replay_test PRIVATE lob_core lob_paths GTest::gtest_main)
add_test(NAME replay COMMAND replay_test)
