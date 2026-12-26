cmake_minimum_required(VERSION 3.21)
project(quicksilver VERSION 0.1.0 LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(FATAL_ERROR "Quicksilver targets Linux. On Windows, build inside WSL.")
endif()

option(QUICKSILVER_BUILD_TESTS "Build the test suite" ON)
option(QUICKSILVER_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(QUICKSILVER_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(quicksilver_core STATIC
  src/byte_buffer.cpp
  src/clock.cpp
  src/commands/dispatcher.cpp
  src/commands/info.cpp
  src/network/client_table.cpp
  src/network/connection.cpp
  src/network/epoll.cpp
  src/network/server.cpp
  src/persistence/crc32c.cpp
  src/persistence/wal.cpp
  src/persistence/wal_format.cpp
  src/protocol/request_parser.cpp
  src/protocol/resp_writer.cpp
  src/storage/expiration_heap.cpp
  src/storage/hash_table.cpp
  src/storage/lru_list.cpp
  src/storage/siphash.cpp
  src/storage/store.cpp)
target_include_directories(quicksilver_core PUBLIC include)

add_executable(quicksilver src/main.cpp)
target_link_libraries(quicksilver PRIVATE quicksilver_core)

foreach(target quicksilver_core quicksilver)
  target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wshadow -Wconversion)
endforeach()

add_subdirectory(benchmarks)

if(QUICKSILVER_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
