# NET MCU (RP2350A): keyboard scan, BQ25798 + TUSB320, CYW43 Wi-Fi with lwIP sockets for the UI MCU,
# and TLS for those sockets (core/src/tls.c on mbedTLS, with the CA bundle).
set(FW ${CMAKE_CURRENT_LIST_DIR}/..)
set(MBEDTLS ${PICO_SDK_PATH}/lib/mbedtls)
file(GLOB MBEDTLS_SRC ${MBEDTLS}/library/*.c)
set_source_files_properties(${MBEDTLS_SRC} PROPERTIES COMPILE_OPTIONS "-w")
add_executable(comp_net main.c link_net.c keyscan.c power.c wifi.c
    ${FW}/core/src/tls.c ${FW}/core/src/heap.c ${FW}/core/src/cabundle.c ${MBEDTLS_SRC})
target_include_directories(comp_net PRIVATE ${CMAKE_CURRENT_LIST_DIR} ${FW}/core/include ${MBEDTLS}/include ${FW}/core/mbedtls)
target_compile_definitions(comp_net PRIVATE MBEDTLS_CONFIG_FILE="comp_mbedtls_config.h")
target_compile_options(comp_net PRIVATE -Wall -Wno-unused-parameter)
target_link_libraries(comp_net pico_stdlib pico_bootrom pico_rand hardware_i2c hardware_uart hardware_clocks pico_cyw43_arch_lwip_poll comp_common)
target_compile_definitions(comp_net PRIVATE PICO_STACK_SIZE=0x4000)   # mbedTLS handshakes want several KB
pico_enable_stdio_usb(comp_net 0)
pico_enable_stdio_uart(comp_net 0)             # UART0 is the MCU link
pico_add_extra_outputs(comp_net)
