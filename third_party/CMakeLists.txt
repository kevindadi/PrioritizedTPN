# Local third-party dependencies bundled as Git submodules.
# CMake never fetches from Git or the network during configure or build.

function(ptpn_require_submodule rel_path marker_file)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${rel_path}/${marker_file}")
        message(FATAL_ERROR
            "Missing bundled submodule 'third_party/${rel_path}'. "
            "Run: git submodule update --init --recursive")
    endif()
endfunction()

# Allow subprojects with older cmake_minimum_required() declarations (such as
# nlohmann_json v3.11.2) to configure cleanly under CMake 4.x.
if(NOT DEFINED CMAKE_POLICY_VERSION_MINIMUM)
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
endif()

ptpn_require_submodule("json" "CMakeLists.txt")
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
set(JSON_Install OFF CACHE BOOL "" FORCE)
add_subdirectory(json EXCLUDE_FROM_ALL)
# ArthurSonzogni/nlohmann_json_cmake_fetchcontent omits nlohmann_json.natvis while
# its CMakeLists.txt attaches it to INTERFACE_SOURCES under MSVC.
if(TARGET nlohmann_json AND NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/json/nlohmann_json.natvis")
    set_target_properties(nlohmann_json PROPERTIES INTERFACE_SOURCES "")
endif()

ptpn_require_submodule("CLI11" "CMakeLists.txt")
set(CLI11_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CLI11_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CLI11_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(CLI11_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(CLI11 EXCLUDE_FROM_ALL)

ptpn_require_submodule("fmt" "CMakeLists.txt")
set(FMT_DOC OFF CACHE BOOL "" FORCE)
set(FMT_TEST OFF CACHE BOOL "" FORCE)
set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(fmt EXCLUDE_FROM_ALL)

ptpn_require_submodule("spdlog" "CMakeLists.txt")
set(SPDLOG_FMT_EXTERNAL ON CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_EXAMPLE_HO OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(SPDLOG_BUILD_TESTS_HO OFF CACHE BOOL "" FORCE)
set(SPDLOG_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(spdlog EXCLUDE_FROM_ALL)

ptpn_require_submodule("unordered_dense" "CMakeLists.txt")
add_subdirectory(unordered_dense EXCLUDE_FROM_ALL)

ptpn_require_submodule("googletest" "CMakeLists.txt")
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
add_subdirectory(googletest EXCLUDE_FROM_ALL)

option(PTPN_ENABLE_HIGHS "Build bundled HiGHS LP/MILP solver" ON)
if(PTPN_ENABLE_HIGHS)
    ptpn_require_submodule("HiGHS" "CMakeLists.txt")
    enable_language(C)
    set(_ptpn_saved_build_testing "${BUILD_TESTING}")
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(FAST_BUILD ON CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_CXX_EXAMPLE OFF CACHE BOOL "" FORCE)
    set(HIGHS_NO_DEFAULT_THREADS ON CACHE BOOL "" FORCE)
    set(ZLIB OFF CACHE BOOL "" FORCE)
    add_subdirectory(HiGHS EXCLUDE_FROM_ALL)
    if(TARGET highs)
        target_include_directories(highs INTERFACE
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/HiGHS/src>"
            "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/HiGHS>"
        )
        if(NOT TARGET highs::highs)
            add_library(highs::highs ALIAS highs)
        endif()
    endif()
    set(BUILD_TESTING "${_ptpn_saved_build_testing}" CACHE BOOL "" FORCE)
    unset(_ptpn_saved_build_testing)
endif()
