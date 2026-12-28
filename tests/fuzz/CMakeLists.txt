# libFuzzer harnesses (spec §12), built with -DENABLE_FUZZ=on.
# libFuzzer requires Clang; with GCC the targets are skipped gracefully.
if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(STATUS "ENABLE_FUZZ: libFuzzer needs Clang; skipping fuzz targets")
    return()
endif()

# without this the library under test gives the fuzzer no coverage to steer by
target_compile_options(reynard_core PRIVATE -fsanitize=fuzzer-no-link)
target_link_options(reynard PRIVATE -fsanitize=fuzzer-no-link)

set(RX_FUZZERS dbf memo index journal rxp rpp prg)
foreach(_t ${RX_FUZZERS})
    add_executable(fuzz_${_t} fuzz_${_t}.c)
    target_link_libraries(fuzz_${_t} PRIVATE reynard_core)
    target_compile_definitions(fuzz_${_t} PRIVATE
        RX_FIXTURES="${CMAKE_SOURCE_DIR}/testdata/gen")
    target_compile_options(fuzz_${_t} PRIVATE -fsanitize=fuzzer,undefined -g)
    target_link_options(fuzz_${_t} PRIVATE -fsanitize=fuzzer,undefined)
    list(APPEND RX_FUZZ_TARGETS fuzz_${_t})
endforeach()

# starting corpus for all of them, in fuzz-seeds/<target>
add_custom_target(fuzz-seeds
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/make_seeds.sh $<TARGET_FILE:reynard>
            ${CMAKE_CURRENT_BINARY_DIR}/fuzz-seeds
    DEPENDS reynard
    COMMENT "Write the fuzzing seeds")
add_custom_target(fuzzers DEPENDS ${RX_FUZZ_TARGETS} fuzz-seeds)
