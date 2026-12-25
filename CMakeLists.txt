cmake_minimum_required(VERSION 3.24)

project(cuw4 VERSION 0.1.0 DESCRIPTION "framework for building memory allocators" LANGUAGES C CXX)

# the size of a pointer rejects 32-bit programs (-m32) on a 64-bit system
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR
        "cuw4 supports 64-bit programs on Linux x86-64 only, the target is "
        "${CMAKE_SYSTEM_NAME} ${CMAKE_SYSTEM_PROCESSOR}, a pointer has ${CMAKE_SIZEOF_VOID_P} bytes"
    )
endif()

option(CUW4_BUILD_SHARED "build cuw4 as a shared library" ON)
option(CUW4_BUILD_TESTS "build tests" ${PROJECT_IS_TOP_LEVEL})
option(CUW4_BUILD_BENCHMARKS "build benchmarks" OFF)
option(CUW4_ENABLE_CHECKS "enable debug checks, critical checks are always enabled" ON)
option(CUW4_ENABLE_ASAN "build with AddressSanitizer" OFF)
option(CUW4_ENABLE_TSAN "build with ThreadSanitizer" OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# sanitizers are applied to everything, googletest included
if(CUW4_ENABLE_ASAN AND CUW4_ENABLE_TSAN)
    message(FATAL_ERROR "asan and tsan cannot be enabled together")
elseif(CUW4_ENABLE_ASAN)
    set(sanitizer_flags -fsanitize=address -fno-omit-frame-pointer)
elseif(CUW4_ENABLE_TSAN)
    set(sanitizer_flags -fsanitize=thread)
endif()
add_compile_options(${sanitizer_flags})
add_link_options(${sanitizer_flags})

find_package(Threads REQUIRED)

add_subdirectory(cuw4)

if(CUW4_BUILD_TESTS)
    include(FetchContent)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG v1.17.0
        GIT_SHALLOW ON
        EXCLUDE_FROM_ALL
        SYSTEM
    )
    set(BUILD_GMOCK OFF)
    set(INSTALL_GTEST OFF)
    FetchContent_MakeAvailable(googletest)
    set_target_properties(gtest gtest_main PROPERTIES COMPILE_WARNING_AS_ERROR OFF)

    enable_testing()
    add_subdirectory(tests)
endif()

if(CUW4_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()
