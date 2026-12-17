# The component of the program: the drivers (drv/esp32/), the runtime of
# ia-atmos/lang (src/runtime/*.c), and the C that the compiler emits for
# the program, one file per module (the program and the modules of env/
# that it imports).

get_filename_component(REPO "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

set(ATMOS_LANG "${REPO}/ext/lang" CACHE PATH "checkout of ia-atmos/lang")
set(ATMOS_APP  "${REPO}/app/init.atm" CACHE FILEPATH "the Atmos program")
# 16 bytes each: app/init.atm needs fewer than 64 (measured on the host)
set(ATMOS_STK  1024 CACHE STRING "entries of the value stack of the runtime")
# reals as C float, in the single-precision FPU of the ESP32 (atmos-lang#3)
option(ATMOS_REAL_FLOAT "reals are 32-bit floats" ON)
# integers of 32 bits (with ATMOS_REAL_FLOAT, a value has 8 bytes instead
# of 16), and the time in milliseconds (with 32-bit integers, the time
# since boot in microseconds would wrap after 35 minutes): use both
option(ATMOS_INT_32  "integers are 32 bits" OFF)
option(ATMOS_TIME_MS "the unit of time is the millisecond" OFF)
# the clock never blocks and each step emits :debug.fps (env/debug.atm counts
# them): the most steps per second, to evaluate the implementation
option(ESP32_FPS "steps as fast as possible, each emitting :debug.fps" OFF)
set(ATMOS_PIN "" CACHE STRING "checks of pin: empty (all), unchecked, or off (pin for tasks and pools only, no collection of cycles)")

set(RT "${ATMOS_LANG}/src/runtime")
file(GLOB RT_SRC "${RT}/*.c")

# The program as C, at configure time, so that its files (one per
# module) are known to the build; CMake configures again when a file of
# Atmos changes.
set(APP_C_DIR "${CMAKE_CURRENT_BINARY_DIR}/app_c")
set(APP_C "")
if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    # the compiler, a host tool, built with the host C compiler
    set(ATMOS "${ATMOS_LANG}/atmos")
    execute_process(
        COMMAND ${CMAKE_COMMAND} -E env "PATH=/usr/bin:/bin:$ENV{PATH}"
                make -C "${ATMOS_LANG}" atmos "CC=cc -D_DEFAULT_SOURCE -Wl,--no-as-needed -lm"
        RESULT_VARIABLE RES OUTPUT_QUIET)
    if(NOT RES EQUAL 0)
        message(FATAL_ERROR "the Atmos compiler did not build (${ATMOS_LANG})")
    endif()

    # The environment, with the options of the build that the compiler
    # must know (the unit of the time literals, the bounds of numbers):
    # env/env.atm, and an env.cfg made of the options above (env/env.cfg
    # is the build of the host).
    set(ENV_DIR "${CMAKE_CURRENT_BINARY_DIR}/atmos_env")
    file(MAKE_DIRECTORY "${ENV_DIR}")
    configure_file("${REPO}/env/env.atm" "${ENV_DIR}/env.atm" COPYONLY)
    set(ATM_OPTS "")
    if(ATMOS_TIME_MS)
        list(APPEND ATM_OPTS "clock=:ms")
    endif()
    if(ATMOS_INT_32)
        list(APPEND ATM_OPTS "integer=32")
    endif()
    if(ATMOS_REAL_FLOAT)
        list(APPEND ATM_OPTS "float=32")
    endif()
    if(ATMOS_PIN STREQUAL "unchecked")
        list(APPEND ATM_OPTS "pin=:unchecked")
    elseif(ATMOS_PIN STREQUAL "off")
        list(APPEND ATM_OPTS "pin=:off")
    elseif(NOT ATMOS_PIN STREQUAL "")
        message(FATAL_ERROR "ATMOS_PIN: expected unchecked or off, got '${ATMOS_PIN}'")
    endif()
    string(JOIN ", " ATM_OPTS_S ${ATM_OPTS})
    file(WRITE "${ENV_DIR}/env.cfg.new" "[ atm = [${ATM_OPTS_S}] ]\n")
    configure_file("${ENV_DIR}/env.cfg.new" "${ENV_DIR}/env.cfg" COPYONLY)

    file(REMOVE_RECURSE "${APP_C_DIR}")
    execute_process(
        COMMAND "${ATMOS}" "--env=${ENV_DIR}/" "--emit=c:${APP_C_DIR}" "${ATMOS_APP}"
        WORKING_DIRECTORY "${REPO}"
        RESULT_VARIABLE RES
        ERROR_VARIABLE ERR
        OUTPUT_QUIET)
    if(NOT RES EQUAL 0)
        message(FATAL_ERROR "atmos: ${ATMOS_APP}:\n${ERR}")
    endif()
    file(GLOB APP_C "${APP_C_DIR}/*.c")

    file(GLOB ENV_SRC "${REPO}/env/*.atm")
    get_filename_component(APP_DIR "${ATMOS_APP}" DIRECTORY)
    file(GLOB_RECURSE APP_SRC "${APP_DIR}/*.atm")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 ${ENV_SRC} ${APP_SRC} "${ATMOS_APP}")
endif()

idf_component_register(
    SRCS
        ${RT_SRC}
        ${APP_C}
        "${REPO}/drv/err.c"
        "${REPO}/drv/src.c"
        "${REPO}/drv/esp32/main.c"
        "${REPO}/drv/esp32/clock.c"
        "${REPO}/drv/esp32/mem.c"
        "${REPO}/drv/esp32/gpio.c"
        "${REPO}/drv/esp32/pcnt.c"
        "${REPO}/drv/esp32/uart.c"
        "${REPO}/drv/esp32/ir.c"
        "${REPO}/drv/esp32/decoder.c"
        "${REPO}/drv/esp32/radio.c"
        "${REPO}/drv/esp32/espnow.c"
        "${REPO}/drv/esp32/wifi.c"
        "${REPO}/drv/esp32/prefs.c"
        "${REPO}/drv/esp32/sleep.c"
        "${REPO}/drv/esp32/ble.c"
        "posix/posix.c"
    INCLUDE_DIRS
        "${REPO}/drv"
        "${RT}"
    PRIV_INCLUDE_DIRS
        "posix"
    REQUIRES
        esp_timer esp_rom esp_driver_gpio esp_driver_ledc esp_driver_rmt
        esp_driver_pcnt esp_driver_uart esp_adc nvs_flash esp_wifi esp_event esp_netif
        app_update bootloader_support spi_flash esp_partition bt
)

if(NOT CMAKE_BUILD_EARLY_EXPANSION)
    # the generic driver of the runtime, under another name: app_main
    # (drv/esp32/main.c) calls it
    set_source_files_properties("${RT}/main.c"
        PROPERTIES COMPILE_DEFINITIONS "main=atmos_main")
    # no clock of the runtime (no nanosleep in newlib of ESP-IDF): the
    # environment (env/env.atm) sleeps
    set_source_files_properties("${RT}/clock.c"
        PROPERTIES COMPILE_DEFINITIONS "ATM_NO_CLOCK")

    target_compile_definitions(${COMPONENT_LIB} PRIVATE A_STK_MAX=${ATMOS_STK})
    if(ATMOS_REAL_FLOAT)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE ATM_FLOAT_32)
    endif()
    if(ATMOS_INT_32)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE ATM_INTEGER_32)
    endif()
    if(ATMOS_PIN STREQUAL "unchecked")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE ATM_PIN_UNCHECKED)
    elseif(ATMOS_PIN STREQUAL "off")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE ATM_PIN_OFF)
    endif()
    if(ESP32_FPS)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE ESP32_FPS)
    endif()
    if(ATMOS_TIME_MS)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE ATM_CLOCK_MS)
    endif()
    target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-error -Wno-unused-parameter)
endif()
