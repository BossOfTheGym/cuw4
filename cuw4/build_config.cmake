# Build-time config. Everything here can be set with -DCUW4_<NAME>=<value>:
# * defaults of the runtime config, CUW4_<SECTION>_<KEY> for every key of cuw4.conf, which is the only place with the standard ones;
# * tunable constants, listed at the end of this file.
#
# The values get into config.hpp and from there into conf.hpp, which checks them. A copy of cuw4.conf with the defaults of the build is
# written for the installation.
#
# An empty value stands for the standard one. So the cache of an old build directory does not hide a change of the standard value.

set(cuw4_config_names "")
set(cuw4_config_defines "")

# The standard value defines the type: a number, a switch or a word. Sets cuw4_config_value to the value in the format of cuw4.conf.
function(cuw4_config_add name standard description)
    set(${name} "" CACHE STRING "${description}, empty: ${standard}")
    set(value "${${name}}")
    if(value STREQUAL "")
        set(value "${standard}")
    endif()

    if(standard MATCHES "^[0-9]+$")
        # a zero in front would make the number octal in C++, a number of 20 digits may not fit into 64 bits
        string(LENGTH "${value}" length)
        if(NOT value MATCHES "^(0|[1-9][0-9]*)$" OR length GREATER 19)
            message(FATAL_ERROR "${name} must be a number, not \"${value}\"")
        endif()
        set(literal ${value})
    elseif(standard MATCHES "^(on|off)$")
        string(TOLOWER "${value}" value)
        if(NOT value MATCHES "^(on|off)$")
            message(FATAL_ERROR "${name} must be on or off, not \"${value}\"")
        endif()
        string(COMPARE EQUAL "${value}" "on" is_on)
        if(is_on)
            set(literal 1)
        else()
            set(literal 0)
        endif()
    else()
        if(NOT value MATCHES "^[A-Za-z_][A-Za-z0-9_]*$")
            message(FATAL_ERROR "${name} must be a word, not \"${value}\"")
        endif()
        set(literal "\"${value}\"")
    endif()

    set(cuw4_config_value "${value}" PARENT_SCOPE)
    set(cuw4_config_names ${cuw4_config_names} ${name} PARENT_SCOPE)
    set(cuw4_config_defines "${cuw4_config_defines}#define ${name} ${literal}\n" PARENT_SCOPE)
endfunction()

# Line by line and not as a list: cmake does not split lists inside of square brackets.
set(standard_config ${PROJECT_SOURCE_DIR}/cuw4.conf)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${standard_config})
file(READ ${standard_config} rest)
set(build_config "")
while(rest MATCHES "^([^\n]*)\n(.*)$")
    set(line "${CMAKE_MATCH_1}")
    set(rest "${CMAKE_MATCH_2}")
    if(line MATCHES "^\\[([a-z_]+)\\]$")
        set(section ${CMAKE_MATCH_1})
    elseif(line MATCHES "^([a-z0-9_]+) = (.+)$")
        set(key ${CMAKE_MATCH_1})
        set(standard "${CMAKE_MATCH_2}")
        string(TOUPPER "CUW4_${section}_${key}" name)
        cuw4_config_add(${name} "${standard}" "default of ${key} in [${section}]")
        set(line "${key} = ${cuw4_config_value}")
    endif()
    string(APPEND build_config "${line}\n")
endwhile()
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/cuw4.conf CONTENT "${build_config}" @ONLY)

# explained in conf.hpp
cuw4_config_add(CUW4_CONFIG_VARIABLE CUW4_CONFIG "environment variable with the path to the config file")
cuw4_config_add(CUW4_MIN_CHUNK_SIZE_LOG2 14 "lower limit of min_chunk_size_log2")
cuw4_config_add(CUW4_MAX_REGION_SIZE_LOG2 42 "upper limit of region_size_log2")
cuw4_config_add(CUW4_ARENA_LIST_PROBES 4 "spare arenas tried per small allocation")
cuw4_config_add(CUW4_CHUNK_SHARE_LOG2 6 "part of the memory of a category that a new chunk may take")
cuw4_config_add(CUW4_GRAVEYARD_SLOTS 16 "slots for tlas of dead threads")
cuw4_config_add(CUW4_SEGMENT_ARENAS on "arenas in segments instead of pools")

configure_file(config.hpp.in ${generated_include_dir}/cuw4/base/config.hpp @ONLY)
