# UI MCU (RP2350B): the portable core and apps + the device platform.
set(FW ${CMAKE_CURRENT_LIST_DIR}/..)
file(GLOB_RECURSE CORE_SRC CONFIGURE_DEPENDS ${FW}/core/src/*.c ${FW}/core/apps/*.c)
set(FATFS ${FW}/third_party/fatfs)
set(MBEDTLS ${PICO_SDK_PATH}/lib/mbedtls)
file(GLOB MBEDTLS_SRC ${MBEDTLS}/library/*.c)

add_executable(comp_ui
    main.c sys_ui.c link_ui.c dvi_text.c font8x16.c
    drivers/emmc.c drivers/sdcard.c drivers/usb.c
    ${FW}/platform/vfs_fatfs.c ${FW}/platform/net_link.c
    ${FATFS}/ff.c ${FATFS}/ffunicode.c
    ${MBEDTLS_SRC}
    ${CORE_SRC})
set_source_files_properties(${MBEDTLS_SRC} PROPERTIES COMPILE_OPTIONS "-w")
target_compile_definitions(comp_ui PRIVATE MBEDTLS_CONFIG_FILE="comp_mbedtls_config.h")
set_source_files_properties(${FATFS}/ff.c ${FATFS}/ffunicode.c PROPERTIES COMPILE_OPTIONS "-w")
pico_generate_pio_header(comp_ui ${CMAKE_CURRENT_LIST_DIR}/drivers/emmc.pio)
target_include_directories(comp_ui PRIVATE ${CMAKE_CURRENT_LIST_DIR} ${FW}/core/include ${FW}/platform ${FATFS}
    ${MBEDTLS}/include ${FW}/core/mbedtls)
target_compile_options(comp_ui PRIVATE -Wall -Wno-unused-parameter -Wno-format-truncation)
target_link_libraries(comp_ui pico_stdlib pico_aon_timer pico_unique_id pico_rand hardware_dma hardware_irq hardware_pio
    hardware_pwm hardware_i2c hardware_spi hardware_uart hardware_watchdog tinyusb_device tinyusb_host
    comp_common pico_bootsel_via_double_reset)   # double-tap the pinhole RESET -> USB update drive
# The UI MCU is an RP2350B (QFN-80, GPIO0-47: eMMC on GPIO30-36); the NET MCU stays RP2350A.
target_compile_definitions(comp_ui PRIVATE PICO_RP2350A=0
    PICO_HEAP_SIZE=0x8000                        # newlib only (printf); apps use the arena
    PICO_STACK_SIZE=0x4000)
pico_enable_stdio_usb(comp_ui 0)                 # our own USB stack (console + drive), see drivers/usb.c
pico_enable_stdio_uart(comp_ui 0)                # UART0 is the MCU link, UART1 the printer
pico_add_extra_outputs(comp_ui)
