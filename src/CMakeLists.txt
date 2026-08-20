# Implementations behind the headers in include/lob. Kept out of the headers
# because none of it is hot-path: capability probing, calibration and drop
# accounting run at startup or shutdown, and histogram reporting runs after
# measurement is finished.
add_library(lob_core STATIC
  core/tsc.cpp
  core/histogram.cpp
  core/net.cpp
  core/rx_backends.cpp
  core/alloc_guard.cpp
)
target_link_libraries(lob_core PUBLIC lob)

# io_uring is optional. Its absence removes two backends from the comparison
# rather than failing the build, so the project still builds on a machine
# without liburing -- and says so instead of silently reporting fewer results.
find_path(LIBURING_INCLUDE_DIR liburing.h)
find_library(LIBURING_LIBRARY uring)
if(LIBURING_INCLUDE_DIR AND LIBURING_LIBRARY)
  message(STATUS "liburing found: io_uring receive backends enabled")
  target_compile_definitions(lob_core PUBLIC LOB_HAVE_IOURING=1)
  target_include_directories(lob_core PUBLIC ${LIBURING_INCLUDE_DIR})
  target_link_libraries(lob_core PUBLIC ${LIBURING_LIBRARY})
else()
  message(WARNING "liburing not found: io_uring backends will be unavailable")
  target_compile_definitions(lob_core PUBLIC LOB_HAVE_IOURING=0)
endif()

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
