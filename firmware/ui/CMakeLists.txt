# UI MCU (RP2350B): the portable core and apps + the device platform.
set(FW ${CMAKE_CURRENT_LIST_DIR}/..)
file(GLOB_RECURSE CORE_SRC CONFIGURE_DEPENDS ${FW}/core/src/*.c ${FW}/core/apps/*.c)
# SSH crypto (X25519, Ed25519, ChaCha20-Poly1305): Monocypher, CC0 / BSD-2
list(APPEND CORE_SRC ${FW}/third_party/monocypher/monocypher.c ${FW}/third_party/monocypher/monocypher-ed25519.c)
set(FATFS ${FW}/third_party/fatfs)
list(REMOVE_ITEM CORE_SRC ${FW}/core/src/tls.c ${FW}/core/src/cabundle.c)   # TLS runs on the NET MCU

add_executable(comp_ui
    main.c sys_ui.c link_ui.c dvi_text.c font8x16.c
    drivers/emmc.c drivers/sdcard.c drivers/usb.c
    ${FW}/platform/vfs_fatfs.c ${FW}/platform/net_link.c
    ${FATFS}/ff.c ${FATFS}/ffunicode.c
    ${CORE_SRC})
set_source_files_properties(${FATFS}/ff.c ${FATFS}/ffunicode.c PROPERTIES COMPILE_OPTIONS "-w")
pico_generate_pio_header(comp_ui ${CMAKE_CURRENT_LIST_DIR}/drivers/emmc.pio)
target_include_directories(comp_ui PRIVATE ${CMAKE_CURRENT_LIST_DIR} ${FW}/core/include ${FW}/platform ${FATFS} ${FW}/third_party/monocypher)
target_compile_options(comp_ui PRIVATE -Wall -Wno-unused-parameter -Wno-format-truncation)
# fails the link if static data grows into the stack (see ram_guard.ld)
target_link_options(comp_ui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/ram_guard.ld)
set_property(TARGET comp_ui APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/ram_guard.ld)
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
