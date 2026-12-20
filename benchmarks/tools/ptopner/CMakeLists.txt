cmake_minimum_required(VERSION 3.16)
project(PToPNer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
  set(PTOPNER_WARNING_FLAGS /W3)
else()
  set(PTOPNER_WARNING_FLAGS -Wall -Wextra -Wno-unused-parameter)
endif()

add_library(ptopner_core STATIC
    src/core/marking_set.cpp
    src/model/ptopn_model.cpp
    src/io/parser.cpp
    src/io/reporter.cpp
    src/net/net_ops.cpp
    src/graph/state_graph.cpp
    src/verify/verifier.cpp
    src/state.cpp
    src/tctl/runtime_sync.cpp
    src/tctl/state_lists.cpp
    src/tctl/sat.cpp
)
target_include_directories(ptopner_core PUBLIC include)
target_compile_options(ptopner_core PRIVATE ${PTOPNER_WARNING_FLAGS})

add_executable(ptopner src/cli/main.cpp)
target_link_libraries(ptopner PRIVATE ptopner_core)
target_compile_options(ptopner PRIVATE ${PTOPNER_WARNING_FLAGS})

option(PTOPNER_BUILD_TESTING "Build PToPNer unit tests (requires Catch2)" ON)

if(PTOPNER_BUILD_TESTING)
  include(FetchContent)
  FetchContent_Declare(
      Catch2
      GIT_REPOSITORY https://github.com/catchorg/Catch2.git
      GIT_TAG v3.5.4
  )
  FetchContent_MakeAvailable(Catch2)

  enable_testing()

  add_executable(ptopner_tests
      tests/test_marking_set.cpp
      tests/test_parser.cpp
      tests/test_golden_rt_system.cpp
  )
  target_link_libraries(ptopner_tests PRIVATE ptopner_core Catch2::Catch2WithMain)
  target_compile_definitions(ptopner_tests PRIVATE
      PTOPNER_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
  )
  target_compile_options(ptopner_tests PRIVATE ${PTOPNER_WARNING_FLAGS})

  include(Catch)
  catch_discover_tests(ptopner_tests)
endif()
