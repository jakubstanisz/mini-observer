# libFuzzer targets. The core is compiled again with coverage instrumentation, and with
# checksum verification off so that inputs get past it.
add_library(mobs_fuzz_core STATIC ${MOBS_SOURCES})
target_include_directories(mobs_fuzz_core PUBLIC ${PROJECT_SOURCE_DIR}/src ${PROJECT_BINARY_DIR}/generated)
target_include_directories(mobs_fuzz_core SYSTEM PRIVATE ${ZSTD_INCLUDE_DIR})
target_compile_definitions(mobs_fuzz_core PUBLIC FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION)
target_compile_options(mobs_fuzz_core PUBLIC -fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=undefined -g)
target_link_options(mobs_fuzz_core PUBLIC -fsanitize=address,undefined)
target_link_libraries(mobs_fuzz_core PUBLIC httpd_core PRIVATE simdjson::simdjson ${ZSTD_LIBRARY})

foreach(name query wal segment)
    add_executable(fuzz_${name} fuzz_${name}.cpp)
    target_link_libraries(fuzz_${name} PRIVATE mobs_fuzz_core)
    target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer)
endforeach()
add_executable(make_corpus make_corpus.cpp)
target_link_libraries(make_corpus PRIVATE mobs_fuzz_core)
