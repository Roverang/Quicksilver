# Use an installed GoogleTest if there is one, otherwise a pinned download.
find_package(GTest QUIET)
if(NOT GTest_FOUND)
  include(FetchContent)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.17.0.tar.gz
    URL_HASH SHA256=65fab701d9829d38cb77c14acdc431d2108bfdbf8979e40eb8ae567edf10b27c
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(googletest)
endif()
include(GoogleTest)

add_executable(unit_tests
  unit/byte_buffer_test.cpp
  unit/client_table_test.cpp
  unit/connection_test.cpp
  unit/dispatcher_test.cpp
  unit/epoll_test.cpp
  unit/eviction_test.cpp
  unit/expiration_heap_test.cpp
  unit/hash_table_test.cpp
  unit/lru_list_test.cpp
  unit/request_parser_test.cpp
  unit/resp_writer_test.cpp
  unit/siphash_test.cpp
  unit/store_test.cpp
  unit/wal_format_test.cpp
  unit/wal_test.cpp)
target_link_libraries(unit_tests PRIVATE quicksilver_core GTest::gtest_main)
target_compile_options(unit_tests PRIVATE -Wall -Wextra)
gtest_discover_tests(unit_tests TEST_PREFIX "unit.")

# Loaded into the server by the persistence tests to simulate disk faults.
add_library(fault_injection SHARED integration/fault_injection.cpp)
target_compile_options(fault_injection PRIVATE -Wall -Wextra -fno-sanitize=all)

# Each class starts its own servers on kernel-assigned ports, so ctest -j is safe.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
foreach(entry
    server:Protocol server:Storage server:Concurrency server:Lifecycle server:RedisCli
    stress:Scale stress:SlowClient stress:Fairness stress:Fuzz
    expiration:Expiration memory:Memory persistence:Persistence
    loadgen:LoadGenerator)
  string(REPLACE ":" ";" entry ${entry})
  list(GET entry 0 file)
  list(GET entry 1 suite)
  add_test(NAME integration.${suite}
    COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/integration/${file}_test.py
            ${suite}Test -v)
  set_tests_properties(integration.${suite} PROPERTIES
    ENVIRONMENT "QUICKSILVER_BIN=$<TARGET_FILE:quicksilver>;QUICKSILVER_FAULTS=$<TARGET_FILE:fault_injection>;LOADGEN_BIN=$<TARGET_FILE:loadgen>"
    SKIP_RETURN_CODE 77
    TIMEOUT 60)
endforeach()

# A short run; see docs/persistence.md for longer ones.
add_test(NAME integration.Crash
  COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/integration/crash_harness.py
          --campaigns 16 --cycles 4 --jobs 4)
set_tests_properties(integration.Crash PROPERTIES
  ENVIRONMENT "QUICKSILVER_BIN=$<TARGET_FILE:quicksilver>;QUICKSILVER_FAULTS=$<TARGET_FILE:fault_injection>"
  TIMEOUT 120)

# The demonstration checks every reply, so running it keeps it from going stale.
add_test(NAME integration.Demo
  COMMAND ${Python3_EXECUTABLE} -B ${PROJECT_SOURCE_DIR}/scripts/demo.py $<TARGET_FILE:quicksilver>)
set_tests_properties(integration.Demo PROPERTIES TIMEOUT 60)
