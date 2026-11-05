cmake_minimum_required(VERSION 3.25)
project(disk_space_allocator VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(Threads REQUIRED)

add_library(disk_space_allocator STATIC src/allocator.cpp src/sharded_allocator.cpp
                                        src/append_stream.cpp)
add_library(disk_space::allocator ALIAS disk_space_allocator)
target_compile_features(disk_space_allocator PUBLIC cxx_std_23)
target_include_directories(disk_space_allocator PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
target_link_libraries(disk_space_allocator PRIVATE Threads::Threads)

# Compile the public header with the selected C++23 compiler/standard library.
# This checks declarations only and does not claim runtime functionality.
file(GENERATE
  OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/interface_check.cpp"
  CONTENT "#include <disk_space/allocator.hpp>\n"
)
add_library(interface_check OBJECT "${CMAKE_CURRENT_BINARY_DIR}/interface_check.cpp")
target_link_libraries(interface_check PRIVATE disk_space::allocator)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(disk_space_allocator PRIVATE -Wall -Wextra -Wpedantic -Werror)
  target_compile_options(interface_check PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()
add_custom_target(check-interface DEPENDS interface_check)

# Workload runner core: random writes/deletes until full. Public API only.
add_library(disk_space_workload STATIC tools/workload.cpp)
target_include_directories(disk_space_workload PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/tools")
target_link_libraries(disk_space_workload PUBLIC disk_space::allocator)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(disk_space_workload PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_executable(workload_runner tools/workload_runner.cpp)
target_link_libraries(workload_runner PRIVATE disk_space_workload)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(workload_runner PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

# Policy experiments: an extent-map simulator compared against the real allocator.
add_executable(policy_compare experiments/policy_compare.cpp)
target_include_directories(policy_compare PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/experiments")
target_link_libraries(policy_compare PRIVATE disk_space_workload)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(policy_compare PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_executable(thread_scaling experiments/thread_scaling.cpp)
target_link_libraries(thread_scaling PRIVATE disk_space::allocator Threads::Threads)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(thread_scaling PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

add_executable(preallocation_compare experiments/preallocation_compare.cpp)
target_link_libraries(preallocation_compare PRIVATE disk_space::allocator)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(preallocation_compare PRIVATE -Wall -Wextra -Wpedantic -Werror)
endif()

include(CTest)
if(BUILD_TESTING)
  # White-box tests may include src/ for the test-only layout accessor.
  function(add_allocator_test name)
    add_executable(${name}_test tests/${name}_test.cpp)
    target_link_libraries(${name}_test PRIVATE disk_space::allocator)
    target_include_directories(${name}_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
                                                    "${CMAKE_CURRENT_SOURCE_DIR}/experiments")
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
      target_compile_options(${name}_test PRIVATE -Wall -Wextra -Wpedantic -Werror)
    endif()
    add_test(NAME ${name} COMMAND ${name}_test)
  endfunction()

  add_allocator_test(allocator_initialization)
  add_allocator_test(allocator_search)
  add_allocator_test(allocator_allocate)
  add_allocator_test(allocator_release)
  add_allocator_test(allocator_size_class)
  add_allocator_test(allocator_class_index)
  add_allocator_test(allocator_good_fit)
  add_allocator_test(allocator_concurrency)
  add_allocator_test(allocator_reservation)
  add_allocator_test(append_stream)
  add_allocator_test(sharded_allocator)
  target_link_libraries(sharded_allocator_test PRIVATE disk_space_workload Threads::Threads)
  target_link_libraries(allocator_concurrency_test PRIVATE Threads::Threads)
  add_allocator_test(workload)
  target_link_libraries(workload_test PRIVATE disk_space_workload)
  add_allocator_test(extent_sim)
  target_link_libraries(extent_sim_test PRIVATE disk_space_workload)

  # Smoke tests for the command line: every scenario fills 1 GiB; bad input exits non-zero.
  add_test(NAME workload_runner_all_1gib
           COMMAND workload_runner --scenario all --capacity-gib 1)
  add_test(NAME workload_runner_rejects_bad_scenario
           COMMAND workload_runner --scenario no-such-scenario)
  set_tests_properties(workload_runner_rejects_bad_scenario PROPERTIES WILL_FAIL TRUE)
endif()
