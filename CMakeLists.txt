cmake_minimum_required(VERSION 3.27)

project(PTPN LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# The diagnostic catalog is embedded as C++ string literals and contains UTF-8
# glyphs (→, ≥, —). Without /utf-8, MSVC decodes the sources using the ANSI
# code page, so the catalog ends up with bytes that are not valid UTF-8 and
# nlohmann/json's dump() throws when the `explain` envelope is serialized.
if(MSVC)
    add_compile_options(/utf-8)
endif()

include(CTest)

# Bundled local Git submodules (zero network access during configure/build).
add_subdirectory(third_party)

# Module libraries. Each target owns one layer of the pipeline and declares
# only the dependencies it actually uses, so build order and layering stay
# explicit. `PTPN_core` below is the aggregate used by the executables.
add_library(ptpn_types STATIC
    src/model/types.cpp
)
target_include_directories(ptpn_types PUBLIC src)

# Platform probes shared by the application layer and the analysis core (the
# process memory ceiling behind --max-memory).
add_library(ptpn_platform STATIC
    src/common/memory.cpp
)
target_include_directories(ptpn_platform PUBLIC src)
if(WIN32)
    # GetProcessMemoryInfo (src/common/memory.cpp) lives in the psapi library.
    target_link_libraries(ptpn_platform PUBLIC psapi)
endif()

# Structured, versioned diagnostics shared by the parsers, the pipeline and
# the CLI. nlohmann/json is a PUBLIC dependency because the envelope
# serialization is part of this library's API.
add_library(ptpn_diagnostics STATIC
    src/common/diagnostics.cpp
    src/common/diagnostic_codes.cpp
)
target_include_directories(ptpn_diagnostics PUBLIC src)
target_link_libraries(ptpn_diagnostics
    PUBLIC
    nlohmann_json::nlohmann_json
)

add_library(ptpn_json STATIC
    src/parse/json.cpp
)
target_link_libraries(ptpn_json
    PUBLIC
    ptpn_types
    ptpn_tdg
    ptpn_diagnostics
    nlohmann_json::nlohmann_json
    PRIVATE
    spdlog::spdlog
)

# Header-only: TDG JSON loading lives in the parse layer (ptpn_parser), so the
# model layer has no dependency on it.
add_library(ptpn_tdg INTERFACE)
target_link_libraries(ptpn_tdg
    INTERFACE
    ptpn_types
)

add_library(ptpn_petri STATIC
    src/model/petri.cpp
)
target_link_libraries(ptpn_petri
    PUBLIC
    ptpn_types
    PRIVATE
    spdlog::spdlog
)

add_library(ptpn_export STATIC
    src/export/export_ptpn.cpp
    src/export/export_dot.cpp
    src/export/scg_dot.cpp
    src/export/tdg_mermaid.cpp
    src/export/wcet_json.cpp
)
target_link_libraries(ptpn_export
    PUBLIC
    nlohmann_json::nlohmann_json
    ptpn_petri
    ptpn_reachability
    ptpn_tdg
    PRIVATE
    spdlog::spdlog
)

add_library(ptpn_lowering STATIC
    src/lower/tdg2pn/tdg2pn.cpp
    src/lower/tdg2pn/vertex_lowering.cpp
    src/lower/tdg2pn/edge_lowering.cpp
    src/lower/tdg2pn/binding_lowering.cpp
    src/lower/tdg2pn/resource_lowering.cpp
    src/lower/tdg2pn/task_metadata.cpp
    src/lower/tdg2pn/preemption.cpp
    src/lower/tdg2pn/policy_priorities.cpp
)
target_link_libraries(ptpn_lowering
    PUBLIC
    ptpn_petri
    ptpn_tdg
    PRIVATE
    spdlog::spdlog
)

add_library(ptpn_parser STATIC
    src/parse/ptpn_parser.cpp
)
target_link_libraries(ptpn_parser
    PUBLIC
    ptpn_petri
    ptpn_diagnostics
)

add_library(ptpn_dbm STATIC
    src/analysis/dbm/dbm.cpp
    src/analysis/dbm/dbm_clocks.cpp
    src/analysis/dbm/dbm_relations.cpp
)
target_link_libraries(ptpn_dbm
    PUBLIC
    ptpn_types
)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64|x64")
    if(MSVC)
        set(_ptpn_simd_flags /arch:AVX2)
    else()
        include(CheckCXXCompilerFlag)
        check_cxx_compiler_flag("-mavx2" PTPN_HAVE_MAVX2)
        if(PTPN_HAVE_MAVX2)
            set(_ptpn_simd_flags -mavx2)
        endif()
    endif()
    if(_ptpn_simd_flags)
        target_compile_options(ptpn_dbm PUBLIC ${_ptpn_simd_flags})
    endif()
    unset(_ptpn_simd_flags)
endif()

add_library(ptpn_reachability STATIC
    src/analysis/reachability/flat_sc_graph.cpp
    src/analysis/reachability/state_arena.cpp
    src/analysis/reachability/state_class.cpp
    src/analysis/reachability/ptpn_analysis.cpp
    src/analysis/reachability/state_class_layout.cpp
    src/analysis/reachability/state_class_firing.cpp
    src/analysis/reachability/canonicalization.cpp
    src/analysis/reachability/scheduling.cpp
    src/analysis/reachability/scheduling/edf.cpp
    src/analysis/reachability/scheduling/fifo.cpp
    src/analysis/reachability/scheduling/firing_rule.cpp
    src/analysis/reachability/scheduling/llf.cpp
    src/analysis/reachability/scheduling/pcp.cpp
    src/analysis/reachability/scheduling/pip.cpp
    src/analysis/reachability/scheduling/policy_common.cpp
    src/analysis/reachability/scheduling/policy_factory.cpp
    src/analysis/reachability/scheduling/srp.cpp
    src/analysis/reachability/scheduling/static_priority.cpp
    src/analysis/reachability/scheduling/task_lock_topology.cpp
    src/analysis/reachability/symmetry.cpp
)
target_link_libraries(ptpn_reachability
    PUBLIC
    ptpn_dbm
    ptpn_petri
    unordered_dense::unordered_dense
    PRIVATE
    ptpn_platform
    spdlog::spdlog
)

add_library(ptpn_lp STATIC
    src/analysis/lp/lp_solver.cpp
    src/analysis/lp/path_witness_lp.cpp
)
target_include_directories(ptpn_lp PUBLIC src)
target_link_libraries(ptpn_lp
    PUBLIC
    ptpn_petri
    PRIVATE
    highs::highs
)

add_library(ptpn_metrics STATIC
    src/analysis/metrics/metrics.cpp
    src/analysis/metrics/metrics_json.cpp
    src/analysis/metrics/metrics_structural.cpp
    src/analysis/metrics/metrics_timing.cpp
    src/analysis/metrics/metrics_deadlock.cpp
    src/analysis/metrics/metrics_locks.cpp
    src/analysis/metrics/metrics_utilisation.cpp
)
target_link_libraries(ptpn_metrics
    PUBLIC
    ptpn_reachability
    PRIVATE
    ptpn_lp
)

# Analysis-side structural reductions (per-task cone projection).
add_library(ptpn_reductions STATIC
    src/analysis/reductions/cone_projection.cpp
)
target_link_libraries(ptpn_reductions
    PUBLIC
    ptpn_petri
)

# Deterministic core-allocation explorer: evaluates candidate assignments with
# the exact state-class analysis and reports feasible/Pareto allocations.
add_library(ptpn_allocation STATIC
    src/analysis/allocation/allocation.cpp
    src/analysis/allocation/allocation_pruner.cpp
)
target_link_libraries(ptpn_allocation
    PUBLIC
    ptpn_tdg
    PRIVATE
    ptpn_lp
    ptpn_metrics
    ptpn_lowering
    nlohmann_json::nlohmann_json
    spdlog::spdlog
)

# Application layer: CLI-free pipelines and command entry points. The layer is
# split into four cohesive targets so `check` only needs the input/support
# layer, while pipeline, analysis and allocation stay out of its link interface.
#
# Shared options, legacy diagnostics rendering, memory accounting and the
# timing/log helpers.
add_library(ptpn_app_support STATIC
    src/app/common.cpp
    src/app/input.cpp
    src/app/logging.cpp
)
target_include_directories(ptpn_app_support PUBLIC src)
target_link_libraries(ptpn_app_support
    PUBLIC
    ptpn_diagnostics
    ptpn_tdg
    ptpn_types
    PRIVATE
    ptpn_json
    ptpn_platform
    spdlog::spdlog
)

# `ptpn check`: parse and validate only; deliberately independent of lowering,
# analysis and allocation.
add_library(ptpn_app_describe STATIC
    src/app/describe.cpp
)
target_include_directories(ptpn_app_describe PUBLIC src)
target_link_libraries(ptpn_app_describe
    PUBLIC
    ptpn_app_support
    ptpn_lowering
    PRIVATE
    ptpn_json
    spdlog::spdlog
)

add_library(ptpn_app_check STATIC
    src/app/check_cmd.cpp
)
target_link_libraries(ptpn_app_check
    PUBLIC
    ptpn_app_support
    PRIVATE
    ptpn_json
    nlohmann_json::nlohmann_json
)

# Lowering adaptation, analysis orchestration/result diagnostics and the
# TDG/PTPN pipeline entry points.
add_library(ptpn_app_pipelines STATIC
    src/app/analysis.cpp
    src/app/lowering.cpp
    src/app/pipelines.cpp
)
target_link_libraries(ptpn_app_pipelines
    PUBLIC
    ptpn_app_support
    PRIVATE
    ptpn_export
    ptpn_json
    ptpn_lowering
    ptpn_metrics
    ptpn_parser
    ptpn_petri
    ptpn_reachability
    ptpn_reductions
    ptpn_tdg
    nlohmann_json::nlohmann_json
    spdlog::spdlog
)

# Core-allocation driver. Kept separate so the check path never links the
# allocation search or its lowering/metrics dependencies.
add_library(ptpn_app_allocation STATIC
    src/app/allocation_cmd.cpp
)
target_link_libraries(ptpn_app_allocation
    PUBLIC
    ptpn_allocation
    ptpn_app_support
    PRIVATE
    ptpn_json
    ptpn_tdg
    spdlog::spdlog
)

# The check path must stay independent of lowering, analysis and allocation.
# This runs after every library target is defined so none can be skipped merely
# because it did not exist yet.
#
# Walk the transitive INTERFACE_LINK_LIBRARIES closure: a static library's
# PRIVATE dependencies are propagated to consumers as $<LINK_ONLY:...> and
# therefore still end up on the check link line. Every raw dependency entry is
# first matched against the forbidden names, so generator expressions and
# aliases cannot hide one. Aliases are then resolved and checked under their
# real target name. Imported targets (containing "::") and generator
# expressions that cannot be resolved at configure time are skipped only after
# that boundary check; a visited list guards against cycles.
set(_ptpn_app_check_forbidden
    ptpn_allocation
    ptpn_dbm
    ptpn_lowering
    ptpn_lp
    ptpn_metrics
    ptpn_reachability
    ptpn_reductions
)
set(_ptpn_app_check_forbidden_regex
    "(^|[^A-Za-z0-9_])ptpn_(allocation|dbm|lowering|lp|metrics|reachability|reductions)([^A-Za-z0-9_]|$)"
)
set(_ptpn_app_check_queue ptpn_app_check)
set(_ptpn_app_check_visited)
while(_ptpn_app_check_queue)
    list(POP_FRONT _ptpn_app_check_queue _ptpn_target)
    if(_ptpn_target MATCHES "${_ptpn_app_check_forbidden_regex}")
        message(FATAL_ERROR
            "ptpn_app_check must not pull analysis/allocation dependencies "
            "(transitive dependency: ${_ptpn_target})")
    endif()
    if(NOT TARGET "${_ptpn_target}")
        continue()
    endif()
    get_target_property(_ptpn_app_check_alias "${_ptpn_target}" ALIASED_TARGET)
    if(NOT _ptpn_app_check_alias STREQUAL "_ptpn_app_check_alias-NOTFOUND")
        set(_ptpn_target "${_ptpn_app_check_alias}")
        if(_ptpn_target MATCHES "${_ptpn_app_check_forbidden_regex}")
            message(FATAL_ERROR
                "ptpn_app_check must not pull analysis/allocation dependencies "
                "(transitive dependency: ${_ptpn_target})")
        endif()
    endif()
    if(_ptpn_target IN_LIST _ptpn_app_check_visited)
        continue()
    endif()
    list(APPEND _ptpn_app_check_visited "${_ptpn_target}")
    get_target_property(_ptpn_app_check_deps "${_ptpn_target}" INTERFACE_LINK_LIBRARIES)
    if(NOT _ptpn_app_check_deps)
        continue()
    endif()
    foreach(_ptpn_dep IN LISTS _ptpn_app_check_deps)
        if(_ptpn_dep MATCHES "^\\$<LINK_ONLY:(.+)>$")
            set(_ptpn_dep "${CMAKE_MATCH_1}")
        endif()
        # Check the raw entry (including any unresolved generator-expression
        # text) before any entry is skipped.
        if(_ptpn_dep MATCHES "${_ptpn_app_check_forbidden_regex}")
            message(FATAL_ERROR
                "ptpn_app_check must not pull analysis/allocation dependencies "
                "(transitive dependency: ${_ptpn_dep})")
        endif()
        if(_ptpn_dep MATCHES "^\\$<")
            continue()  # generator expression: not resolvable at configure time
        endif()
        if(_ptpn_dep MATCHES "::")
            continue()  # imported target
        endif()
        if(NOT TARGET "${_ptpn_dep}")
            continue()
        endif()
        list(APPEND _ptpn_app_check_queue "${_ptpn_dep}")
    endforeach()
endwhile()
unset(_ptpn_app_check_queue)
unset(_ptpn_app_check_visited)
unset(_ptpn_app_check_forbidden)
unset(_ptpn_app_check_forbidden_regex)
unset(_ptpn_app_check_alias)
unset(_ptpn_app_check_deps)
unset(_ptpn_dep)
unset(_ptpn_target)

# Aggregate facade kept for the executables and tests.
add_library(PTPN_core INTERFACE)
target_link_libraries(PTPN_core
    INTERFACE
    ptpn_types
    ptpn_diagnostics
    ptpn_json
    ptpn_tdg
    ptpn_petri
    ptpn_export
    ptpn_lowering
    ptpn_parser
    ptpn_dbm
    ptpn_lp
    ptpn_reachability
    ptpn_metrics
    ptpn_reductions
    ptpn_allocation
    ptpn_app_support
    ptpn_app_check
    ptpn_app_describe
    ptpn_app_pipelines
    ptpn_app_allocation
    ptpn_mcp
    spdlog::spdlog
)

# CLI layer: CLI11 option registration and dispatch for the `ptpn`
# subcommands. It maps CLI strings into the option structs from app/common.h;
# the pipeline entry points live in app/pipelines.h.
# MCP server: newline-delimited JSON-RPC on stdio for LLM clients. It shells
# out to the ptpn binary so a tool call cannot corrupt the protocol stream.
add_library(ptpn_mcp STATIC
    src/mcp/server.cpp
)
target_include_directories(ptpn_mcp PUBLIC src)
target_link_libraries(ptpn_mcp
    PUBLIC
    ptpn_diagnostics
)

add_library(ptpn_cli STATIC
    src/cli/option_groups.cpp
    src/cli/commands/tdg_cmd.cpp
    src/cli/commands/ptpn_cmd.cpp
    src/cli/commands/check_cmd.cpp
    src/cli/commands/describe_cmd.cpp
    src/cli/commands/explain_cmd.cpp
    src/cli/commands/mcp_cmd.cpp
    src/cli/commands/allocate_cmd.cpp
)
target_include_directories(ptpn_cli PUBLIC src)
target_link_libraries(ptpn_cli
    PUBLIC
    ptpn_app_pipelines
    ptpn_app_allocation
    ptpn_app_check
    ptpn_app_describe
    ptpn_mcp
    CLI11::CLI11
)

# Main executable: diagnostics envelope scaffolding and subcommand dispatch.
add_executable(ptpn
    src/cli/main.cpp
)
target_link_libraries(ptpn PRIVATE ptpn_cli CLI11::CLI11 ptpn_platform spdlog::spdlog)

# Test subdirectory
add_subdirectory(test)

# Expose compile_commands.json at repo root for IDE/clangd. Only the Ninja and
# Makefile generators actually write the file (the Visual Studio generator
# ignores CMAKE_EXPORT_COMPILE_COMMANDS), so leave any existing copy alone for
# other generators.
#
# A symbolic link is the preferred form because it follows the configured build
# directory, but Windows only permits symlink creation for elevated or
# Developer-Mode accounts. CMake writes compile_commands.json only after
# configure finishes, so on the first configure the copy has to be deferred to
# build time; later configures can copy it directly.
if(CMAKE_EXPORT_COMPILE_COMMANDS AND CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
    set(_ptpn_compile_commands_json "${CMAKE_BINARY_DIR}/compile_commands.json")
    set(_ptpn_compile_commands_link "${CMAKE_SOURCE_DIR}/compile_commands.json")
    if(EXISTS "${_ptpn_compile_commands_link}" AND NOT IS_SYMLINK "${_ptpn_compile_commands_link}")
        file(REMOVE "${_ptpn_compile_commands_link}")
    endif()
    if(NOT EXISTS "${_ptpn_compile_commands_link}")
        file(CREATE_LINK
            "${_ptpn_compile_commands_json}"
            "${_ptpn_compile_commands_link}"
            SYMBOLIC
            RESULT _ptpn_compile_commands_result
        )
        if(NOT _ptpn_compile_commands_result STREQUAL "0")
            if(EXISTS "${_ptpn_compile_commands_json}")
                file(COPY_FILE
                    "${_ptpn_compile_commands_json}"
                    "${_ptpn_compile_commands_link}"
                )
                message(STATUS
                    "compile_commands.json copied to the source tree "
                    "(symlink unavailable: ${_ptpn_compile_commands_result})")
            else()
                add_custom_target(ptpn_compile_commands ALL
                    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                        "${_ptpn_compile_commands_json}"
                        "${_ptpn_compile_commands_link}"
                    COMMENT "Copying compile_commands.json to the source tree"
                    VERBATIM
                )
                message(STATUS
                    "compile_commands.json will be copied on build "
                    "(symlink unavailable: ${_ptpn_compile_commands_result})")
            endif()
        endif()
    endif()
    unset(_ptpn_compile_commands_json)
    unset(_ptpn_compile_commands_link)
    unset(_ptpn_compile_commands_result)
endif()
