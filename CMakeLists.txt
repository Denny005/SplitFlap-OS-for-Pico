cmake_minimum_required(VERSION 3.13)
include(pico_sdk_import.cmake)

project(pico2w_splitflap C CXX)

pico_sdk_init()

# ============================================================================
# Source files — one directory per module
# ============================================================================
add_executable(main
    # Main entry point
    main.cpp

    # Config Manager — runtime configuration + flash persistence
    config/config_manager.cpp

    # I/O — shift registers (74HC595 output, 74HC165 input) + USB console
    io/shift_register.cpp
    io/serial_console.cpp

    # Stepper Driver — smooth kinematic acceleration
    stepper/stepper_driver.cpp

    # Split-Flap Digit — state machine of a single digit
    digit/splitflap_digit.cpp

    # Animation Controller — coordinates digit motion
    animation/animation_controller.cpp

    # Show Controller — stack of shows and their screens + scheduler
    display/show_controller.cpp
    display/scheduler.cpp

    # Network — WiFi, NTP, HTTP, UDP, MQTT
    network/wifi_manager.cpp
    network/ntp_client.cpp
    network/http_server.cpp
    network/udp_server.cpp
    network/mqtt_client.cpp
    network/protocol_manager.cpp
    network/show_request.cpp

    # Web UI — HTML/CSS/JS generator
    web/web_ui.cpp
)

# ============================================================================
# Include directories — allow #include "module/file.h"
# ============================================================================
target_include_directories(main PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}
    ${CMAKE_CURRENT_LIST_DIR}/config
    ${CMAKE_CURRENT_LIST_DIR}/io
    ${CMAKE_CURRENT_LIST_DIR}/stepper
    ${CMAKE_CURRENT_LIST_DIR}/digit
    ${CMAKE_CURRENT_LIST_DIR}/animation
    ${CMAKE_CURRENT_LIST_DIR}/display
    ${CMAKE_CURRENT_LIST_DIR}/network
    ${CMAKE_CURRENT_LIST_DIR}/web
)

# ============================================================================
# Linked libraries
# ============================================================================
target_link_libraries(main
    pico_stdlib                             # Base Pico SDK (GPIO, timer, stdio)
    pico_cyw43_arch_lwip_threadsafe_background  # WiFi + lwIP (bare-metal, background IRQ)
    hardware_flash                          # Flash operations (config persistence)
    hardware_spi                            # SPI peripheral (shift registers)
    hardware_sync                           # Synchronization primitives (disable IRQ)
    hardware_watchdog                       # Watchdog timer (reboot)
    pico_lwip_mqtt                          # lwIP MQTT client
    pico_lwip_mdns                          # mDNS responder (splitflap.local)
    pico_bootrom                            # reset_usb_boot (firmware update)
)

# ============================================================================
# Output configuration
# ============================================================================
pico_enable_stdio_usb(main 1)    # USB serial console enabled
pico_enable_stdio_uart(main 0)   # UART console disabled

# Prevent Pico from freezing when USB terminal disconnects or buffer fills up
target_compile_definitions(main PRIVATE
    PICO_STDIO_USB_STDOUT_TIMEOUT_US=10000
)

# Generate the UF2 file for flashing via BOOTSEL
pico_add_extra_outputs(main)