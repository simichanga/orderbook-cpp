add_executable(lob_tests
    test_order_book.cpp
    test_order_pool.cpp
    test_price_levels.cpp
    test_gateway.cpp
    test_differential.cpp
    test_itch.cpp
    test_spsc_queue.cpp
    test_meta.cpp
    test_id_map.cpp
)
target_link_libraries(lob_tests PRIVATE lob::lob lob_dev GTest::gtest_main)

find_package(Threads REQUIRED)
target_link_libraries(lob_tests PRIVATE Threads::Threads)

include(GoogleTest)
gtest_discover_tests(lob_tests DISCOVERY_MODE PRE_TEST)
