# Implementations behind the headers in include/lob. Kept out of the headers
# because none of it is hot-path: capability probing, calibration and drop
# accounting run at startup or shutdown, and histogram reporting runs after
# measurement is finished.
add_library(lob_core STATIC
  core/tsc.cpp
  core/histogram.cpp
  core/net.cpp
)
target_link_libraries(lob_core PUBLIC lob)

# feedsim and the engine include headers as "src/...", so the project root has
# to be on the include path for them.
add_library(lob_paths INTERFACE)
target_include_directories(lob_paths INTERFACE ${CMAKE_SOURCE_DIR})

add_executable(feedsim
  feedsim/main.cpp
  feedsim/generator.cpp
)
target_link_libraries(feedsim PRIVATE lob_core lob_paths)

add_executable(bookengine
  engine/main.cpp
)
target_link_libraries(bookengine PRIVATE lob_core lob_paths)
