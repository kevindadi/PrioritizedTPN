enable_testing()

# Extended scheduler policy suites (EDF, FIFO, LLF, PIP, PCP, SRP) live in
# test/ext_schedulers/ and are deferred from the default test target while
# scheduling and lowering structures are redesigned.
add_executable(ptpn_test
  test_allocation.cpp
  test_analysis_semantics.cpp
  test_architecture_decoupling.cpp
  test_audit_regressions.cpp
  test_check_cli.cpp
  test_cone_projection.cpp
  test_dataflow_hetero_interrupts.cpp
  test_dbm_simd.cpp
  test_describe.cpp
  test_diagnostics.cpp
  test_explain.cpp
  test_extrapolation.cpp
  test_flat_sc_graph.cpp
  test_invariants.cpp
  test_json_parser.cpp
  test_lp_verification.cpp
  test_metrics.cpp
  test_minimal_ptpn_and_scg_lp.cpp
  test_output_failures.cpp
  test_parser_robustness.cpp
  test_pipeline_golden.cpp
  test_reference_analysis.cpp
  test_saturation.cpp
  test_screen_reduction.cpp
  test_stage1_soundness.cpp
  test_stage2_schedulers_and_locks.cpp
  test_state_arena.cpp
  test_static_analysis_json.cpp
  test_supp_exp1_mixed_preemption.cpp
  test_supp_exp2_max_suspension.cpp
  test_supp_exp3_decomposition_and_recovery.cpp
  test_symmetry.cpp
  test_tdg2pn_lowering.cpp
  test_tdg_extensions.cpp
  test_tdg_mermaid.cpp
  test_time_horizon.cpp
  test_unsupported_class.cpp
  test_zone_merging.cpp
)

target_link_libraries(ptpn_test
  PRIVATE
  PTPN_core
  nlohmann_json::nlohmann_json
  gtest_main
)

target_compile_definitions(ptpn_test PRIVATE PTPN_CLI_PATH="$<TARGET_FILE:ptpn>")
add_dependencies(ptpn_test ptpn)

target_include_directories(ptpn_test PRIVATE ${CMAKE_SOURCE_DIR}/src)

include(GoogleTest)
gtest_discover_tests(ptpn_test PROPERTIES WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
