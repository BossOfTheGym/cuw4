include(GoogleTest)

# One executable per test_<component>.cpp. Helpers in common/ are header-only, so new files need no changes here.
file(GLOB test_sources CONFIGURE_DEPENDS test_*.cpp)

# non-standard build-time config, see common/build_config.hpp
get_directory_property(config_names DIRECTORY ${PROJECT_SOURCE_DIR}/cuw4 DEFINITION cuw4_config_names)
set(build_config "")
foreach(name IN LISTS config_names)
    if(NOT "${${name}}" STREQUAL "")
        string(APPEND build_config " ${name}=${${name}}")
    endif()
endforeach()

foreach(source IN LISTS test_sources)
    get_filename_component(name ${source} NAME_WE)
    add_executable(${name} ${source})
    target_compile_options(${name} PRIVATE -Wall -Wextra)
    target_include_directories(${name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(${name} PRIVATE
        "CUW4_TEST_BUILD_CONFIG=\"${build_config}\""
        "CUW4_TEST_INSTALLED_CONF=\"${PROJECT_BINARY_DIR}/cuw4/cuw4.conf\""
    )
    target_link_libraries(${name} PRIVATE cuw4 cuw4_core GTest::gtest_main)
    gtest_discover_tests(${name} TEST_PREFIX "${name}." DISCOVERY_MODE PRE_TEST DISCOVERY_TIMEOUT 60)
endforeach()

add_executable(test_api_c test_api_c.c)
target_compile_options(test_api_c PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(test_api_c PROPERTIES C_STANDARD 11 C_EXTENSIONS OFF)
target_link_libraries(test_api_c PRIVATE cuw4)
add_test(NAME test_api_c COMMAND test_api_c)

# sanitizers add their own symbols
if(CUW4_BUILD_SHARED AND NOT CUW4_ENABLE_ASAN AND NOT CUW4_ENABLE_TSAN)
    add_test(NAME test_exports COMMAND
        ${CMAKE_CURRENT_SOURCE_DIR}/check_exports.sh $<TARGET_FILE:cuw4> ${PROJECT_SOURCE_DIR}/cuw4/include/cuw4/cuw4.hpp
    )
endif()

add_test(NAME test_build_config COMMAND
    ${CMAKE_CURRENT_SOURCE_DIR}/check_build_config.sh
    ${PROJECT_SOURCE_DIR} ${CMAKE_CURRENT_BINARY_DIR}/build_config ${CMAKE_CXX_COMPILER}
)
