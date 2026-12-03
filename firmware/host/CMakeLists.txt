# Host build: the portable core + apps on Linux, for development and tests.
#   CC=clang cmake -S firmware/host -B build-host && cmake --build build-host && ctest --test-dir build-host
#   (clang: its AddressSanitizer/UBSan runtimes are installed here; gcc's are not, so gcc builds plain)
#   ./build-host/comp_sim            (interactive, in a terminal of at least 80 x 30)
cmake_minimum_required(VERSION 3.13)
project(comp_host C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug)
endif()

set(FW ${CMAKE_CURRENT_LIST_DIR}/..)
file(GLOB_RECURSE CORE_SRC CONFIGURE_DEPENDS ${FW}/core/src/*.c ${FW}/core/apps/*.c)
set(HOST_SRC ${FW}/host/sys_host.c ${FW}/host/vfs_posix.c ${FW}/host/net_posix.c)

add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wshadow -Wformat=2 -fno-common)
if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

add_library(comp_core STATIC ${CORE_SRC} ${HOST_SRC})
target_include_directories(comp_core PUBLIC ${FW}/core/include ${FW}/common ${FW}/host)
target_link_libraries(comp_core PUBLIC m)

add_executable(comp_sim ${FW}/host/host_main.c)
target_link_libraries(comp_sim comp_core)

file(GLOB TEST_SRC CONFIGURE_DEPENDS ${FW}/tests/*.c)
add_executable(comp_tests ${TEST_SRC})
target_link_libraries(comp_tests comp_core)

enable_testing()
add_test(NAME comp_tests COMMAND comp_tests)
