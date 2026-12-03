# NET MCU (RP2350A): keyboard scan, BQ25798 + TUSB320, CYW43 Wi-Fi with lwIP sockets for the UI MCU.
add_executable(comp_net main.c link_net.c keyscan.c power.c wifi.c)
target_include_directories(comp_net PRIVATE ${CMAKE_CURRENT_LIST_DIR})
target_compile_options(comp_net PRIVATE -Wall -Wno-unused-parameter)
target_link_libraries(comp_net pico_stdlib hardware_i2c hardware_uart pico_cyw43_arch_lwip_poll comp_common)
pico_enable_stdio_usb(comp_net 0)
pico_enable_stdio_uart(comp_net 0)             # UART0 is the MCU link
pico_add_extra_outputs(comp_net)
