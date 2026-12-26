enable_testing()

# Core formal-semantics and I/O regression test suite (DBM, P-TPN firing &
# clock update semantics, schedulers/locks/interrupts, TDG lowering, Path-LP
# verification, state-space reductions, Diagnostics, and JSON/DOT/Mermaid IO).
add_executable(ptpn_test
  test_dbm_and_intervals.cpp
  test_firing_and_clock_semantics.cpp
  test_schedulers_and_locks.cpp
  test_lowering_core.cpp
  test_verification_and_lp.cpp
  test_reductions_core.cpp
  test_io_and_diagnostics.cpp
)

target_link_libraries(ptpn_test
  PRIVATE
  ptpn_io
  gtest_main
)

target_include_directories(ptpn_test PRIVATE ${CMAKE_SOURCE_DIR}/src)

include(GoogleTest)
gtest_discover_tests(ptpn_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
