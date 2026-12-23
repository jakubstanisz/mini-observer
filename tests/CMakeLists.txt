find_package(GTest REQUIRED)
include(GoogleTest)

file(GLOB TEST_SOURCES CONFIGURE_DEPENDS *_test.cpp)
add_executable(mobs_tests ${TEST_SOURCES} asan_options.cpp)
target_link_libraries(mobs_tests PRIVATE mobs_core mobs_flags GTest::gtest GTest::gtest_main)
gtest_discover_tests(mobs_tests DISCOVERY_TIMEOUT 60)

# Kill a real server or agent with SIGKILL at random moments and check what survives.
add_test(NAME crash_recovery COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/crash_test.py $<TARGET_FILE:miniobserver>)
add_test(NAME agent_crash COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/agent_crash_test.py $<TARGET_FILE:miniobserver>)
