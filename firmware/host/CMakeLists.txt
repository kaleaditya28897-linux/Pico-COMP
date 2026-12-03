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
# SSH crypto (X25519, Ed25519, ChaCha20-Poly1305): Monocypher, CC0 / BSD-2
list(APPEND CORE_SRC ${FW}/third_party/monocypher/monocypher.c ${FW}/third_party/monocypher/monocypher-ed25519.c)
# TLS runs below net.h (on the device: the NET MCU), so it goes with the simulator's sockets
list(REMOVE_ITEM CORE_SRC ${FW}/core/src/tls.c ${FW}/core/src/cabundle.c)
set(NET_POSIX ${FW}/host/net_posix.c ${FW}/core/src/tls.c ${FW}/core/src/cabundle.c)
set(HOST_SRC ${FW}/host/sys_host.c)

add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wshadow -Wformat=2 -fno-common)
if(CMAKE_BUILD_TYPE STREQUAL "Debug" AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# mbedTLS from the Pico SDK (the same sources and configuration as the device)
if(DEFINED ENV{PICO_SDK_PATH})
    set(MBEDTLS $ENV{PICO_SDK_PATH}/lib/mbedtls)
else()
    set(MBEDTLS $ENV{HOME}/pico-sdk/lib/mbedtls)
endif()
file(GLOB MBEDTLS_SRC ${MBEDTLS}/library/*.c)
add_library(comp_mbedtls STATIC ${MBEDTLS_SRC})
target_include_directories(comp_mbedtls PUBLIC ${MBEDTLS}/include ${FW}/core/mbedtls)
target_compile_definitions(comp_mbedtls PUBLIC MBEDTLS_CONFIG_FILE="comp_mbedtls_config.h")
target_compile_options(comp_mbedtls PRIVATE -w)

# everything but the file system, so the same core runs on the POSIX sandbox and on FatFs
add_library(comp_base OBJECT ${CORE_SRC} ${HOST_SRC})
target_include_directories(comp_base PUBLIC ${FW}/core/include ${FW}/common ${FW}/host ${FW}/third_party/monocypher)
target_link_libraries(comp_base PUBLIC comp_mbedtls)

add_library(comp_core STATIC $<TARGET_OBJECTS:comp_base> ${FW}/host/vfs_posix.c ${NET_POSIX})
target_include_directories(comp_core PUBLIC ${FW}/core/include ${FW}/common ${FW}/host ${FW}/third_party/monocypher)
target_link_libraries(comp_core PUBLIC comp_mbedtls m)

# the device's file system code (platform/vfs_fatfs.c + FatFs) on a RAM disk
set(FATFS ${FW}/third_party/fatfs)
set_source_files_properties(${FATFS}/ff.c ${FATFS}/ffunicode.c PROPERTIES COMPILE_OPTIONS "-w")
add_executable(fatfs_tests $<TARGET_OBJECTS:comp_base> ${NET_POSIX} ${FW}/platform/vfs_fatfs.c ${FATFS}/ff.c ${FATFS}/ffunicode.c
    ${FW}/tests/fatfs/test_fatfs.c)
target_include_directories(fatfs_tests PRIVATE ${FW}/core/include ${FW}/common ${FW}/host ${FW}/platform ${FATFS})
target_link_libraries(fatfs_tests comp_mbedtls m)

# the UI MCU's network layer (platform/net_link.c) against a scripted NET MCU
add_executable(link_tests $<TARGET_OBJECTS:comp_base> ${FW}/host/vfs_posix.c ${FW}/platform/net_link.c
    ${FW}/tests/link/test_link.c)
target_include_directories(link_tests PRIVATE ${FW}/core/include ${FW}/common ${FW}/host ${FW}/platform)
target_link_libraries(link_tests comp_mbedtls m)

add_executable(comp_sim ${FW}/host/host_main.c)
target_link_libraries(comp_sim comp_core)

file(GLOB TEST_SRC CONFIGURE_DEPENDS ${FW}/tests/*.c)
add_executable(comp_tests ${TEST_SRC})
target_link_libraries(comp_tests comp_core)
target_compile_definitions(comp_tests PRIVATE COMP_TESTS_DIR="${FW}/tests")

enable_testing()
add_test(NAME comp_tests COMMAND comp_tests)
add_test(NAME fatfs_tests COMMAND fatfs_tests)
add_test(NAME link_tests COMMAND link_tests)
