/**
 * @file protocol_manager.h
 * @brief Central manager for communication protocols.
 *
 * This module coordinates starting and stopping of individual
 * communication protocols (HTTP, UDP, MQTT) based on configuration.
 * It allows enabling and disabling protocols at runtime via Web UI.
 *
 * Protocol Overview:
 *
 * | Protocol | Module             | Purpose                         |
 * |----------|--------------------|---------------------------------|
 * | HTTP     | http_server        | Web UI + REST API               |
 * | UDP      | udp_server         | Fast text commands              |
 * | MQTT     | mqtt_client        | IoT integration (pub/sub)       |
 * | NTP      | ntp_client         | Time synchronization (always on)|
 */

#ifndef PROTOCOL_MANAGER_H
#define PROTOCOL_MANAGER_H

// ============================================================================
// --- PROTOCOL MANAGER API ---
// ============================================================================

/**
 * @brief Initializes and starts protocols according to configuration.
 *
 * Reads ProtocolConfig and starts corresponding servers/clients.
 * NTP client is started always (independent of configuration).
 */
void protocol_manager_init();

/**
 * @brief Periodic update of all active protocols.
 *
 * Calls update() functions for MQTT and NTP clients.
 * Should be called in main loop.
 */
void protocol_manager_update();

/**
 * @brief Reloads configuration and updates protocol states.
 *
 * Stops/starts protocols according to new configuration.
 * Executed by the main loop (ACTION_PROTO_RELOAD) after a config change
 * via Web UI. Caller must hold the lwIP lock (cyw43_arch_lwip_begin).
 *
 * @note Port changes of an already-running server still require a reboot;
 *       this only handles enabling/disabling protocols.
 */
void protocol_manager_reload();

#endif // PROTOCOL_MANAGER_H
