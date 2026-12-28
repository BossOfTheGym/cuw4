include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

set(generated_include_dir ${CMAKE_CURRENT_BINARY_DIR}/include)
set(package_dir ${CMAKE_INSTALL_LIBDIR}/cmake/cuw4)

include(build_config.cmake)

file(GLOB_RECURSE headers CONFIGURE_DEPENDS include/*.hpp)
file(GLOB core_sources CONFIGURE_DEPENDS src/base/*.cpp src/sys/*.cpp)
file(GLOB sources CONFIGURE_DEPENDS src/*.cpp src/alloc/*.cpp)

# What the headers need from the system. For programs that use parts of cuw4 without the allocator, the tests among them:
# the shared library does not export internal functions.
add_library(cuw4_core STATIC ${core_sources} ${headers})
add_library(cuw4::core ALIAS cuw4_core)
set_target_properties(cuw4_core PROPERTIES EXPORT_NAME core)

if(CUW4_BUILD_SHARED)
    add_library(cuw4 SHARED)
else()
    add_library(cuw4 STATIC)
endif()
add_library(cuw4::cuw4 ALIAS cuw4)
target_sources(cuw4 PRIVATE ${sources} ${headers})
target_link_libraries(cuw4 PRIVATE cuw4_core)

foreach(target IN ITEMS cuw4_core cuw4)
    target_compile_features(${target} PUBLIC cxx_std_20)
    target_compile_options(${target} PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)
    target_link_libraries(${target} PUBLIC Threads::Threads)
    target_include_directories(${target}
        PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<BUILD_INTERFACE:${generated_include_dir}>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
    )
    set_target_properties(${target} PROPERTIES POSITION_INDEPENDENT_CODE ON)
endforeach()
# The hot paths must be inlined into the functions of the interface. By default gcc lets inlining grow a file by 40 %, with the checks this was
# not enough: PoolSize::at_least, begin_use and end_use became calls, small objects were 15 - 25 % slower. clang does not need it.
target_compile_options(cuw4 PRIVATE $<$<CXX_COMPILER_ID:GNU>:--param=inline-unit-growth=400>)
set_target_properties(cuw4 PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
)
if(CUW4_BUILD_SHARED)
    # nodelete: threads need the library until their death, dlclose must not unmap it
    target_link_options(cuw4 PRIVATE -Wl,-z,nodelete -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
    set_target_properties(cuw4 PROPERTIES LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/exports.map)
endif()

install(TARGETS cuw4 cuw4_core EXPORT cuw4Targets)
install(DIRECTORY include/ ${generated_include_dir}/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/cuw4.conf DESTINATION ${CMAKE_INSTALL_DOCDIR})
install(EXPORT cuw4Targets NAMESPACE cuw4:: DESTINATION ${package_dir})

configure_package_config_file(Config.cmake.in cuw4Config.cmake INSTALL_DESTINATION ${package_dir})
write_basic_package_version_file(cuw4ConfigVersion.cmake COMPATIBILITY SameMinorVersion)
install(
    FILES ${CMAKE_CURRENT_BINARY_DIR}/cuw4Config.cmake ${CMAKE_CURRENT_BINARY_DIR}/cuw4ConfigVersion.cmake
    DESTINATION ${package_dir}
)
