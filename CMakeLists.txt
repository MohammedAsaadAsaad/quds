cmake_minimum_required(VERSION 3.16)
project(quds C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(Threads REQUIRED)

set(QUDS_CORE_SRCS
    src/arena.c
    src/source.c
    src/diag.c
    src/lexer.c
    src/ast.c
    src/parser.c
    src/module.c
    src/sema.c
    src/codegen_c.c
    src/bindgen.c
    src/manifest.c
    src/pkg_lock.c
    src/tools.c
    src/lsp.c
    src/driver.c
)

add_library(quds_core STATIC ${QUDS_CORE_SRCS})
target_include_directories(quds_core PUBLIC src)
if(MSVC)
    target_compile_options(quds_core PRIVATE /W4 /WX)
else()
    target_compile_options(quds_core PRIVATE -Wall -Wextra -Werror -pedantic)
endif()

add_executable(quds src/main.c)
target_link_libraries(quds PRIVATE quds_core)

add_library(quds_rt STATIC runtime/quds_rt.c)
target_include_directories(quds_rt PUBLIC runtime)
target_link_libraries(quds_rt PUBLIC Threads::Threads)

enable_testing()
add_executable(test_unit tests/test_unit.c)
target_link_libraries(test_unit PRIVATE quds_core quds_rt)
add_test(NAME quds_unit_tests COMMAND test_unit WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
