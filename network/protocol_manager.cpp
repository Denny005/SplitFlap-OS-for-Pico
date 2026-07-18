/**
 * @file protocol_manager.cpp
 * @brief Implementation of central protocol manager.
 *
 * Logic:
 * 1. Reads ProtocolConfig from config_manager
 * 2. For each protocol: if enabled, starts server/client
 * 3. NTP client is always started
 * 4. On reload: compares current state with intended and starts/stops
 */

#include "protocol_manager.h"
#include "../config/config_manager.h"
#include "http_server.h"
#include "udp_server.h"
#include "mqtt_client.h"
#include "ntp_client.h"
#include "wifi_manager.h"
#include "pico/cyw43_arch.h"
#include <cstdio>

// ============================================================================
// --- PROTOCOL MANAGER — IMPLEMENTATION ---
// ============================================================================

void protocol_manager_init() {
    SystemConfig* cfg = config_manager_get();

    printf("[PROTO] Initializing protocols...\n");

    // Creating PCBs touches lwIP internals — lock out the background IRQ
    cyw43_arch_lwip_begin();

    // NTP — always on (if we have WiFi)
    if (wifi_manager_is_network_available()) {
        ntp_client_init();
    }

    // HTTP server
    if (cfg->protocols.http_enabled) {
        http_server_start(cfg->protocols.http_port);
    }

    // UDP server
    if (cfg->protocols.udp_enabled) {
        udp_server_start(cfg->protocols.udp_port);
    }

    // MQTT client
    if (cfg->protocols.mqtt_enabled) {
        mqtt_client_start();
    }

    cyw43_arch_lwip_end();

    printf("[PROTO] Protocols initialized (HTTP=%s, UDP=%s, MQTT=%s)\n",
           cfg->protocols.http_enabled ? "ON" : "OFF",
           cfg->protocols.udp_enabled ? "ON" : "OFF",
           cfg->protocols.mqtt_enabled ? "ON" : "OFF");
}

void protocol_manager_update() {
    // NTP update
    cyw43_arch_lwip_begin();
    ntp_client_update();
    cyw43_arch_lwip_end();

    // MQTT update (reconnect, publish)
    cyw43_arch_lwip_begin();
    mqtt_client_update();
    cyw43_arch_lwip_end();

    // WiFi update (reconnect)
    wifi_manager_update();
}

void protocol_manager_reload() {
    SystemConfig* cfg = config_manager_get();
    printf("[PROTO] Reloading protocol configuration...\n");

    // HTTP
    if (cfg->protocols.http_enabled && !http_server_is_running()) {
        http_server_start(cfg->protocols.http_port);
    } else if (!cfg->protocols.http_enabled && http_server_is_running()) {
        http_server_stop();
    }

    // UDP
    if (cfg->protocols.udp_enabled && !udp_server_is_running()) {
        udp_server_start(cfg->protocols.udp_port);
    } else if (!cfg->protocols.udp_enabled && udp_server_is_running()) {
        udp_server_stop();
    }

    // MQTT — check "started", not "connected": a temporarily disconnected
    // client reconnects on its own and must not be restarted here
    if (cfg->protocols.mqtt_enabled && !mqtt_client_is_initialized()) {
        mqtt_client_start();
    } else if (!cfg->protocols.mqtt_enabled && mqtt_client_is_initialized()) {
        mqtt_client_stop();
    }
}
