cmake_minimum_required(VERSION 3.28)
project(miniobserver VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(MOBS_BUILD_TESTS "Build unit and end-to-end tests" ON)
option(MOBS_BUILD_FUZZ "Build libFuzzer targets (needs a clang that ships libFuzzer)" OFF)
option(MOBS_SANITIZE_THREAD "Use TSan instead of ASan+UBSan in Debug" OFF)

# --- Flags shared by every target of this project ---------------------------
add_library(mobs_flags INTERFACE)
target_compile_options(mobs_flags INTERFACE -Wall -Wextra -Wpedantic -Wshadow)
if(MOBS_SANITIZE_THREAD)
    set(_san -fsanitize=thread)
else()
    set(_san -fsanitize=address,undefined -fno-sanitize-recover=undefined)
endif()
target_compile_options(mobs_flags INTERFACE "$<$<CONFIG:Debug>:${_san};-fno-omit-frame-pointer>")
target_link_options(mobs_flags INTERFACE "$<$<CONFIG:Debug>:${_san}>")

# --- httpd: pinned commit plus patches/ --------------------------------------
include(FetchContent)
set(HTTPD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(HTTPD_BUILD_SPIKES OFF CACHE BOOL "" FORCE)
set(HTTPD_SANITIZE_THREAD ${MOBS_SANITIZE_THREAD} CACHE BOOL "" FORCE)
if(APPLE)
    # Imported targets are directory-scoped, and httpd_core links to this one publicly.
    find_package(epoll-shim CONFIG REQUIRED)
endif()
FetchContent_Declare(httpd
        GIT_REPOSITORY https://github.com/jakubstanisz/high-performance-http-server.git
        GIT_TAG 9815834a00ad9e9a249d989a9355d69c65703155
        PATCH_COMMAND ${CMAKE_COMMAND} -DPATCH=${CMAKE_CURRENT_SOURCE_DIR}/patches/httpd-status-codes.patch
                      -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/apply_patch.cmake
        UPDATE_DISCONNECTED ON
        EXCLUDE_FROM_ALL
        SYSTEM)
FetchContent_MakeAvailable(httpd)

# --- Other dependencies: system packages ------------------------------------
find_package(Threads REQUIRED)
find_package(simdjson CONFIG REQUIRED)
find_path(ZSTD_INCLUDE_DIR zstd.h REQUIRED)
find_library(ZSTD_LIBRARY zstd REQUIRED)

# --- Core library -----------------------------------------------------------
file(GLOB MOBS_SOURCES CONFIGURE_DEPENDS src/*/*.cpp)
# The web page is compiled into the binary.
file(GLOB WEB_FILES RELATIVE ${CMAKE_CURRENT_SOURCE_DIR}/web CONFIGURE_DEPENDS web/*.html web/*.css web/js/*.js)
set(WEB_ASSETS "")
foreach(file IN LISTS WEB_FILES)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS web/${file})
    file(READ web/${file} body)
    string(REGEX MATCH "[a-z]+$" extension "${file}")
    string(REPLACE "js" "javascript" type "text/${extension}; charset=utf-8")
    string(REGEX REPLACE "^index.html$" "" path "${file}")
    string(APPEND WEB_ASSETS "    {\"/${path}\", \"${type}\", R\"ASSET(${body})ASSET\"},\n")
endforeach()
configure_file(cmake/web_assets.hpp.in ${CMAKE_CURRENT_BINARY_DIR}/generated/net/web_assets.hpp @ONLY)
add_library(mobs_core STATIC ${MOBS_SOURCES})
target_include_directories(mobs_core PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_include_directories(mobs_core PUBLIC src)
target_include_directories(mobs_core SYSTEM PRIVATE ${ZSTD_INCLUDE_DIR})
target_link_libraries(mobs_core
        PUBLIC httpd_core Threads::Threads
        PRIVATE simdjson::simdjson ${ZSTD_LIBRARY} mobs_flags)

add_executable(miniobserver src/main.cpp)
target_link_libraries(miniobserver PRIVATE mobs_core mobs_flags)

add_executable(loadgen tools/loadgen.cpp)
target_link_libraries(loadgen PRIVATE mobs_core mobs_flags)

add_executable(anomaly_scores tools/anomaly_scores.cpp)
target_link_libraries(anomaly_scores PRIVATE mobs_core mobs_flags)

if(MOBS_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(MOBS_BUILD_FUZZ)
    add_subdirectory(fuzz)
endif()
