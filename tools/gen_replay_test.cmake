# ctest driver: generate a synthetic ITCH file, replay it, and check that the
# replay saw every order it was told about and that every book validated.
#   cmake -DGEN=... -DREPLAY=... -DOUT=... -P gen_replay_test.cmake

execute_process(COMMAND "${GEN}" "${OUT}" 300000 25 7 RESULT_VARIABLE rc OUTPUT_VARIABLE gen_out)
if(NOT rc EQUAL 0)
    message(FATAL_ERROR "itch_gen failed (${rc}): ${gen_out}")
endif()

# once on one thread, once split into a decode thread and a book thread
foreach(mode "" "--threaded")
    execute_process(COMMAND "${REPLAY}" "${OUT}" --no-timing ${mode}
                    RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    message("${out}")
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "itch_replay ${mode} failed (${rc}): ${err}")
    endif()
    if(NOT out MATCHES "unknown refs 0,")
        message(FATAL_ERROR "replay ${mode} saw references to orders it never added")
    endif()
    if(NOT out MATCHES "zero refs 0, duplicate refs 0,")
        message(FATAL_ERROR "replay ${mode} saw an order reference of 0 or one added twice")
    endif()
    if(NOT out MATCHES "0 failed validate")
        message(FATAL_ERROR "a book failed validation after replay ${mode}")
    endif()
endforeach()
file(REMOVE "${OUT}")
