find_package(Threads REQUIRED)

add_executable(lob_bench bench_book.cpp)
target_link_libraries(lob_bench PRIVATE lob::lob lob_dev benchmark::benchmark)

add_executable(lob_latency latency.cpp)
target_include_directories(lob_latency PRIVATE support)
target_link_libraries(lob_latency PRIVATE lob::lob lob_dev)

add_executable(spsc_throughput spsc_throughput.cpp)
target_include_directories(spsc_throughput PRIVATE support)
target_link_libraries(spsc_throughput PRIVATE lob::lob lob_dev Threads::Threads)
