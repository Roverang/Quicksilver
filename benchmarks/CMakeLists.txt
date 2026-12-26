find_package(Threads REQUIRED)
add_executable(loadgen loadgen.cpp)
target_link_libraries(loadgen PRIVATE Threads::Threads)
target_compile_options(loadgen PRIVATE -Wall -Wextra -Wshadow)
