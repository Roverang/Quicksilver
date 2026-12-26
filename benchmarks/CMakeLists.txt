find_package(Threads REQUIRED)
add_executable(loadgen loadgen.cpp)
target_link_libraries(loadgen PRIVATE Threads::Threads)
target_compile_options(loadgen PRIVATE -Wall -Wextra -Wshadow)

add_executable(crc32c_bench crc32c_bench.cpp)
target_link_libraries(crc32c_bench PRIVATE quicksilver_core)
target_compile_options(crc32c_bench PRIVATE -Wall -Wextra -Wshadow)
