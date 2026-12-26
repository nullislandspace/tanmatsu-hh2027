cmake_minimum_required(VERSION 3.16)

# Use the RISC-V cross-compiler toolchain
if(NOT CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_SOURCE_DIR}/toolchain-app.cmake")
endif()

project(app C)

# App source files — add your .c files here
set(APP_SOURCES
    main/main.c
    main/crt0.c
    # The emulator itself: an RV32IMAC interpreter, a model of the CH643Q's
    # peripherals, the badge level on top of that, and the screen it drives.
    # Nothing here touches the firmware image: it runs as flashed.
    main/hh2027/badge.c
    main/hh2027/badge_view.c
    main/hh2027/ch643.c
    main/hh2027/usb_bridge.c
    main/hh2027/ppa_layer.c
    main/hh2027/rv32.c
)

# Automated device tests (main/testkit/, README "Automated device tests").
# Opt-in: uncomment to build them in, and set where shots go. An app
# without SynthEngine3D adds TESTKIT_NO_ENGINE to the definitions.
list(APPEND APP_SOURCES
    main/testkit/debugcon.c
    main/testkit/report.c
    main/testkit/screenshot.c
    # Measurement, not emulation: the MEM and BENCH console verbs (main/hh2027/
    # hh_bench.h). Built with the test kit because nothing in a frame uses it.
    main/hh2027/hh_bench.c
)
add_compile_definitions(TESTKIT_NO_ENGINE HH_TESTKIT SCREENSHOT_DIR="/sd/hh2027/test")

# Include directories — add paths to your headers here
set(APP_INCLUDES
    main
    main/hh2027
    main/testkit
    include
    include/esp_additions/include
)

# Compile app sources as a relocatable object library
add_library(app_obj OBJECT ${APP_SOURCES})
target_include_directories(app_obj PRIVATE ${APP_INCLUDES})
target_compile_options(app_obj PRIVATE
    -Wall -Wextra -Wno-unused-parameter
    -Os -fPIC
    -ffunction-sections -fdata-sections -fno-common
    -D__thread=
    -DESP_PLATFORM
)

# ESP-IDF normally force-includes FreeRTOS headers for all components
target_compile_options(app_obj PRIVATE
    "SHELL:-include freertos/FreeRTOS.h"
    "SHELL:-include freertos/semphr.h"
    "SHELL:-include freertos/task.h"
    "SHELL:-include freertos/queue.h"
    "SHELL:-include freertos/event_groups.h"
)

# The interpreter and the chip model it calls run for ~96% of every frame, so
# they are optimized for speed while the rest of the app keeps the template's
# -Os. CMake puts source options after target options, so this -O2 is the one
# that wins.
set_source_files_properties(main/hh2027/rv32.c main/hh2027/ch643.c
                            PROPERTIES COMPILE_OPTIONS "-O2")

# SynthEngine3D, the 3D engine (https://github.com/nullislandspace/synthengine3D),
# if this app has it. It is not part of the template: an app that wants 3D adds
# it as a git submodule at synthengine3D/ (`make engine`, see README), and this
# block then builds it. Without it every variable below stays empty and the
# link line is exactly the one a plain app has always had, so apps that do not
# use the engine are unaffected by merges from the template.
#
# In this plain-CMake build the engine is a relocatable OBJECT library, so
# add_subdirectory MUST come before the link script's file(GENERATE) for
# $<TARGET_OBJECTS:synthengine3d> to resolve. Linking it to app_obj propagates
# the engine's PUBLIC include directory (synthengine3D/include), which is what
# lets app sources #include "synthengine3d.h"; its object files are folded into
# app.so by the link script below, since the custom command, not CMake, links.
set(ENGINE_OBJS "")
set(ENGINE_DEPS "")
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/synthengine3D/CMakeLists.txt)
    message(STATUS "SynthEngine3D: building synthengine3D/")
    add_subdirectory(synthengine3D)
    target_link_libraries(app_obj PRIVATE synthengine3d)
    set(ENGINE_OBJS "$<JOIN:$<TARGET_OBJECTS:synthengine3d>, >")
    list(APPEND ENGINE_DEPS synthengine3d $<TARGET_OBJECTS:synthengine3d>)
endif()

# TinyUSB for the badge bridge (1209:d643), compiled into app.so from the
# sibling tanmatsu-launcher managed components (same pattern as the plugin
# SDK path). If the sibling is absent the app still builds without the
# bridge; the switch helper then stays unavailable. Vendor config defines
# apply only to these OBJECT libraries, not to app_obj.
set(TINYUSB_OBJS "")
set(TINYUSB_DEPS "")
set(TINYUSB_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../tanmatsu-launcher/managed_components)
if(EXISTS ${TINYUSB_ROOT}/espressif__esp_tinyusb/tinyusb.c
   AND EXISTS ${TINYUSB_ROOT}/espressif__tinyusb/src/tusb.c)
    message(STATUS "TinyUSB: building esp_tinyusb + tinyusb from tanmatsu-launcher")
    add_library(tinyusb_obj OBJECT
        ${TINYUSB_ROOT}/espressif__tinyusb/src/device/usbd.c
        ${TINYUSB_ROOT}/espressif__tinyusb/src/tusb.c
        ${TINYUSB_ROOT}/espressif__tinyusb/src/common/tusb_fifo.c
        ${TINYUSB_ROOT}/espressif__tinyusb/src/portable/synopsys/dwc2/dcd_dwc2.c
        ${TINYUSB_ROOT}/espressif__tinyusb/src/portable/synopsys/dwc2/dwc2_common.c
        ${TINYUSB_ROOT}/espressif__tinyusb/src/class/vendor/vendor_device.c)
    target_include_directories(tinyusb_obj PRIVATE
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/include
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/include_private
        ${TINYUSB_ROOT}/espressif__tinyusb/src
        ${TINYUSB_ROOT}/espressif__tinyusb/src/device
        ${TINYUSB_ROOT}/espressif__tinyusb/src/portable/synopsys/dwc2
        ${APP_INCLUDES})
    target_compile_options(tinyusb_obj PRIVATE
        "SHELL:-include hal/assert.h"
        -Wall -Wextra -Wno-unused-parameter -Os -fPIC
        -ffunction-sections -fdata-sections -fno-common
        -D__thread= -DESP_PLATFORM
        -DCFG_TUSB_MCU=OPT_MCU_ESP32P4
        -DCONFIG_TINYUSB_VENDOR_COUNT=1
        -DCONFIG_TINYUSB_VENDOR_RX_BUFSIZE=256
        -DCONFIG_TINYUSB_VENDOR_TX_BUFSIZE=256
        -DCONFIG_TINYUSB_VENDOR_EPSIZE=64
        -DCONFIG_TINYUSB_MODE_DMA=1
        -DCONFIG_TINYUSB_DEBUG_LEVEL=0)
    add_library(esp_tinyusb_obj OBJECT
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/descriptors_control.c
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/tinyusb.c
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/usb_descriptors.c
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/tinyusb_task.c
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/tinyusb_vbus_monitor.c)
    target_include_directories(esp_tinyusb_obj PRIVATE
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/include
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/include_private
        ${TINYUSB_ROOT}/espressif__tinyusb/src
        ${APP_INCLUDES})
    target_compile_options(esp_tinyusb_obj PRIVATE
        "SHELL:-include hal/assert.h"
        -Wall -Wextra -Wno-unused-parameter -Os -fPIC
        -ffunction-sections -fdata-sections -fno-common
        -D__thread= -DESP_PLATFORM
        -DCFG_TUSB_MCU=OPT_MCU_ESP32P4
        -DCONFIG_TINYUSB_VENDOR_COUNT=1
        -DCONFIG_TINYUSB_VENDOR_RX_BUFSIZE=256
        -DCONFIG_TINYUSB_VENDOR_TX_BUFSIZE=256
        -DCONFIG_TINYUSB_VENDOR_EPSIZE=64
        -DCONFIG_TINYUSB_MODE_DMA=1
        -DCONFIG_TINYUSB_DEBUG_LEVEL=0
        -DCONFIG_TINYUSB_DESC_USE_ESPRESSIF_VID=0
        -DCONFIG_TINYUSB_DESC_CUSTOM_VID=0x1209
        -DCONFIG_TINYUSB_DESC_USE_DEFAULT_PID=0
        -DCONFIG_TINYUSB_DESC_CUSTOM_PID=0xd643
        -DCONFIG_TINYUSB_DESC_BCD_DEVICE=0x0200
        -DCONFIG_TINYUSB_DESC_MANUFACTURER_STRING="Badge.Team"
        -DCONFIG_TINYUSB_DESC_PRODUCT_STRING="Hackerhotel 2027 starfish"
        -DCONFIG_TINYUSB_DESC_SERIAL_STRING="12345678")
    set(TINYUSB_OBJS "$<JOIN:$<TARGET_OBJECTS:tinyusb_obj>, > $<JOIN:$<TARGET_OBJECTS:esp_tinyusb_obj>, >")
    list(APPEND TINYUSB_DEPS tinyusb_obj esp_tinyusb_obj
        $<TARGET_OBJECTS:tinyusb_obj> $<TARGET_OBJECTS:esp_tinyusb_obj>)
    # The bridge (main/hh2027/usb_bridge.c) needs the TinyUSB headers.
    target_include_directories(app_obj PRIVATE
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/include
        ${TINYUSB_ROOT}/espressif__esp_tinyusb/include_private
        ${TINYUSB_ROOT}/espressif__tinyusb/src
        ${TINYUSB_ROOT}/espressif__tinyusb/src/device
        ${TINYUSB_ROOT}/espressif__tinyusb/src/class/vendor)
    target_compile_definitions(app_obj PRIVATE HAVE_TINYUSB_BRIDGE=1)
    # The bridge also needs the vendor config so the buffered vendor
    # API (tud_vendor_available/read/write_flush) is declared.
    target_compile_definitions(app_obj PRIVATE
        CONFIG_TINYUSB_VENDOR_COUNT=1
        CONFIG_TINYUSB_VENDOR_RX_BUFSIZE=256
        CONFIG_TINYUSB_VENDOR_TX_BUFSIZE=256
        CONFIG_TINYUSB_VENDOR_EPSIZE=64
        CONFIG_TINYUSB_MODE_DMA=1
        CONFIG_TINYUSB_DEBUG_LEVEL=0)
endif()

# Collect object files into a list file, then link via a response file
# This avoids issues with generator expressions in custom commands
set(LINK_SCRIPT ${CMAKE_BINARY_DIR}/link_app.sh)
file(GENERATE OUTPUT ${LINK_SCRIPT} CONTENT
"#!/bin/sh
${CMAKE_C_COMPILER} \
    -march=rv32imafc_zicsr_zifencei_zaamo_zalrsc_xesploop_xespv2p1 -mabi=ilp32f \
    -shared -nostdlib \
    -Wl,--gc-sections \
    -Wl,-Bsymbolic \
    -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/app_version.script \
    -Wl,-T,${CMAKE_CURRENT_SOURCE_DIR}/app.ld \
    -Wl,-Map=${CMAKE_BINARY_DIR}/app.map \
    -L${CMAKE_CURRENT_SOURCE_DIR}/fakelib \
    $<JOIN:$<TARGET_OBJECTS:app_obj>, > ${ENGINE_OBJS} \
    ${TINYUSB_OBJS} \
    -lall \
    -o ${CMAKE_BINARY_DIR}/app.so
")

add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/app.so
    COMMAND sh ${LINK_SCRIPT}
    DEPENDS app_obj
        $<TARGET_OBJECTS:app_obj>
        ${ENGINE_DEPS} ${TINYUSB_DEPS}
        ${CMAKE_CURRENT_SOURCE_DIR}/app.ld
        ${CMAKE_CURRENT_SOURCE_DIR}/app_version.script
        ${CMAKE_CURRENT_SOURCE_DIR}/fakelib/liball.so
    COMMENT "Linking app.so"
)

add_custom_target(app ALL DEPENDS ${CMAKE_BINARY_DIR}/app.so)

# Print size after build
add_custom_command(TARGET app POST_BUILD
    COMMAND ${CMAKE_SIZE} ${CMAKE_BINARY_DIR}/app.so
    COMMENT "app.so size:"
)
