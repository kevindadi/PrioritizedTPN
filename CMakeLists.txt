cmake_minimum_required(VERSION 3.16)
project(PrioritizedTPN VERSION 2.0.0 LANGUAGES CXX)

option(BUILD_TESTING "Build tests" ON)
option(PTPN_ENABLE_AVX2 "Enable AVX2 SIMD instructions on x86_64/MSVC" ON)

set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Unified per-variant output directories under the chosen build folder
# (e.g., builds/release/bin, builds/debug/bin, builds/<variant>/lib).
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
foreach(_ptpn_cfg DEBUG RELEASE RELWITHDEBINFO MINSIZEREL)
  set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${_ptpn_cfg} "${CMAKE_BINARY_DIR}/bin")
  set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_${_ptpn_cfg} "${CMAKE_BINARY_DIR}/lib")
  set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_${_ptpn_cfg} "${CMAKE_BINARY_DIR}/lib")
endforeach()

# Vendored submodules (must be added before target-level C++20 features so
# third-party C++11 subprojects like HiGHS keep their own compile settings).
add_subdirectory(third_party)

# 1. Core Utilities & Diagnostics
add_library(ptpn_common STATIC
  src/common/diagnostics.cpp
  src/common/diagnostic_codes.cpp
  src/common/platform.cpp
)
target_compile_features(ptpn_common PUBLIC cxx_std_20)
target_include_directories(ptpn_common PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(ptpn_common PUBLIC fmt::fmt spdlog::spdlog)
if(MSVC)
  target_compile_options(ptpn_common PUBLIC /utf-8 /W3)
else()
  target_compile_options(ptpn_common PUBLIC -Wall -Wextra)
endif()

# 2. Front-End TDG Domain Model & Validation
add_library(ptpn_tdg STATIC
  src/model/tdg/policy.cpp
  src/model/tdg/graph.cpp
  src/model/tdg/validate.cpp
)
target_link_libraries(ptpn_tdg PUBLIC ptpn_common)

# 3. Pure Mathematical P-TPN Net Model
add_library(ptpn_petri STATIC
  src/model/ptpn/interval.cpp
  src/model/ptpn/net.cpp
)
target_link_libraries(ptpn_petri PUBLIC ptpn_common)

# 4. Decoupled Compiler Lowering & Semantic Trace
add_library(ptpn_lower STATIC
  src/lower/policy_priorities.cpp
  src/lower/lower.cpp
)
target_link_libraries(ptpn_lower PUBLIC ptpn_tdg ptpn_petri)

# 5. Pure Symbolic P-TPN State-Class Engine & DBM
add_library(ptpn_engine STATIC
  src/engine/dbm/dbm.cpp
  src/engine/dbm/dbm_clocks.cpp
  src/engine/dbm/dbm_relations.cpp
  src/engine/state_class.cpp
  src/engine/arena.cpp
  src/engine/zone_graph.cpp
  src/engine/semantics.cpp
  src/engine/explorer.cpp
)
target_link_libraries(ptpn_engine PUBLIC ptpn_petri unordered_dense::unordered_dense)
if(PTPN_ENABLE_AVX2)
  if(MSVC)
    target_compile_options(ptpn_engine PRIVATE /arch:AVX2)
  elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    target_compile_options(ptpn_engine PRIVATE -mavx2)
  endif()
endif()

# 6. Analysis Passes, Reductions & External Scheduler Plugins
add_library(ptpn_passes STATIC
  src/passes/probes.cpp
  src/passes/cone_projection.cpp
  src/passes/priority_projection.cpp
  src/passes/symmetry.cpp
  src/passes/ext_schedulers/lock_topology.cpp
  src/passes/ext_schedulers/policy_common.cpp
  src/passes/ext_schedulers/pip_pcp_srp.cpp
  src/passes/ext_schedulers/edf_fifo_llf.cpp
  src/passes/ext_schedulers/factory.cpp
)
target_link_libraries(ptpn_passes PUBLIC ptpn_engine ptpn_lower)

# 7. Verification, LP Solvers, Metrics, Allocation & Workflows
add_library(ptpn_verify STATIC
  src/verify/lp_solver.cpp
  src/verify/path_witness_lp.cpp
  src/verify/metrics.cpp
  src/verify/metrics_timing.cpp
  src/verify/metrics_deadlock.cpp
  src/verify/metrics_suspension.cpp
  src/verify/allocation.cpp
  src/verify/workflows.cpp
)
target_link_libraries(ptpn_verify PUBLIC ptpn_passes PRIVATE highs::highs)

# 8. Unified IO Codecs & Static-Analysis JSON Interface
add_library(ptpn_io STATIC
  src/io/tdg_json_reader.cpp
  src/io/static_analysis_json.cpp
  src/io/json_writers.cpp
  src/io/dot_writers.cpp
  src/io/mermaid_writer.cpp
)
target_link_libraries(ptpn_io PUBLIC ptpn_verify nlohmann_json::nlohmann_json)

# Aggregate Library Target
add_library(PTPN_core INTERFACE)
target_link_libraries(PTPN_core INTERFACE ptpn_io)

# Thin CLI Binary
add_executable(ptpn
  src/cli/main.cpp
  src/cli/commands.cpp
)
target_link_libraries(ptpn PRIVATE PTPN_core CLI11::CLI11)

if(BUILD_TESTING)
  enable_testing()
  add_subdirectory(test)
endif()
