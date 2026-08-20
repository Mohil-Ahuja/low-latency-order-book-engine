# Implementations behind the headers in include/lob. Kept out of the headers
# because none of it is hot-path: capability probing and calibration run once
# at startup, and histogram reporting runs after measurement is finished.
add_library(lob_core STATIC
  core/tsc.cpp
  core/histogram.cpp
)
target_link_libraries(lob_core PUBLIC lob)
