# Allocators are loaded at run time, so the programs are not linked with any of them. See run.py.
foreach(name IN ITEMS speed memory)
    add_executable(bench_${name} ${name}.cpp adapters.cpp)
    target_compile_options(bench_${name} PRIVATE -Wall -Wextra -fno-exceptions -fno-rtti)
    target_include_directories(bench_${name} PRIVATE ${PROJECT_SOURCE_DIR}/cuw4/include)
    target_link_libraries(bench_${name} PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    add_dependencies(bench_${name} cuw4)
endforeach()
