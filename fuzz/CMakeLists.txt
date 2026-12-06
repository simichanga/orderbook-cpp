# every target here is a plain LLVMFuzzerTestOneInput, built two ways:
#
#   <name>_standalone  standalone_main.cpp runs the seed corpus plus mutated
#                      copies of it from a fixed seed. any compiler; it is a
#                      test like the unit tests, so the sanitizer presets
#                      cover it too
#   <name>             a libFuzzer binary, with -DLOB_BUILD_FUZZERS=ON (clang)
#
# the reference book the book fuzzer checks against lives with the tests

set(lob_fuzz_targets fuzz_book fuzz_itch)

foreach(name IN LISTS lob_fuzz_targets)
    if(LOB_BUILD_TESTS)
        add_executable(${name}_standalone ${name}.cpp standalone_main.cpp)
        target_include_directories(${name}_standalone PRIVATE ${PROJECT_SOURCE_DIR}/tests)
        target_link_libraries(${name}_standalone PRIVATE lob::lob lob_dev)
    endif()

    if(LOB_BUILD_FUZZERS)
        add_executable(${name} ${name}.cpp)
        target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/tests)
        target_link_libraries(${name} PRIVATE lob::lob lob_dev)
        target_compile_options(${name} PRIVATE -fsanitize=fuzzer)
        target_link_options(${name} PRIVATE -fsanitize=fuzzer)
    endif()
endforeach()

if(LOB_BUILD_TESTS)
    add_test(NAME fuzz_book_corpus
        COMMAND fuzz_book_standalone --mutate 2000 ${CMAKE_CURRENT_SOURCE_DIR}/corpus/book)
    add_test(NAME fuzz_itch_corpus
        COMMAND fuzz_itch_standalone --mutate 2000 ${CMAKE_CURRENT_SOURCE_DIR}/corpus/itch)
endif()
