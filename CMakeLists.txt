cmake_minimum_required(VERSION 3.13)
include(pico_sdk_import.cmake)

project(pico2w_splitflap C CXX)

pico_sdk_init()

# ============================================================================
# Zdrojové soubory — každý modul ve vlastním adresáři
# ============================================================================
add_executable(main
    # Hlavní vstupní bod
    main.cpp

    # Config Manager — runtime konfigurace + flash persistence
    config/config_manager.cpp

    # I/O — shift registry (74HC595 výstup, 74HC165 vstup) + USB konzole
    io/shift_register.cpp
    io/serial_console.cpp

    # Stepper Driver — plynulá kinematická akcelerace
    stepper/stepper_driver.cpp

    # Split-Flap Digit — stavový automat jednoho digitu
    digit/splitflap_digit.cpp

    # Animation Controller — koordinace pohybu digitů
    animation/animation_controller.cpp

    # Show Controller — zásobník show a jejich screenů + plánovač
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

    # Web UI — generátor HTML/CSS/JS
    web/web_ui.cpp
)

# ============================================================================
# Include directories — umožní #include "modul/soubor.h"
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
# Linkované knihovny
# ============================================================================
target_link_libraries(main
    pico_stdlib                             # Základní Pico SDK (GPIO, timer, stdio)
    pico_cyw43_arch_lwip_threadsafe_background  # WiFi + lwIP (bare-metal, background IRQ)
    hardware_flash                          # Flash operace (pro config persistence)
    hardware_spi                            # SPI peripheral (pro shift registry)
    hardware_sync                           # Synchronizační primitiva (disable IRQ)
    hardware_watchdog                       # Watchdog timer (pro reboot)
    pico_lwip_mqtt                          # lwIP MQTT klient
    pico_lwip_mdns                          # mDNS responder (splitflap.local)
    pico_bootrom                            # reset_usb_boot (firmware update)
)

# ============================================================================
# Výstupní konfigurace
# ============================================================================
pico_enable_stdio_usb(main 1)    # USB sériová konzole zapnuta
pico_enable_stdio_uart(main 0)   # UART konzole vypnuta

# Prevent Pico from freezing when USB terminal disconnects or buffer fills up
target_compile_definitions(main PRIVATE
    PICO_STDIO_USB_STDOUT_TIMEOUT_US=10000
)

# Generovat UF2 soubor pro nahrání přes BOOTSEL
pico_add_extra_outputs(main)

# ============================================================================
# Standalone test for 74HC165 input shift register (optional — built only
# when the source file is present)
# ============================================================================
if(EXISTS ${CMAKE_CURRENT_LIST_DIR}/test_165.cpp)
    add_executable(test_165
        test_165.cpp
    )

    target_include_directories(test_165 PRIVATE ${CMAKE_CURRENT_LIST_DIR})

    target_link_libraries(test_165
        pico_stdlib
        hardware_spi
        hardware_gpio
    )

    pico_enable_stdio_usb(test_165 1)
    pico_enable_stdio_uart(test_165 0)
    pico_add_extra_outputs(test_165)
endif()