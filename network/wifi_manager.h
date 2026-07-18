/**
 * @file wifi_manager.h
 * @brief Manager for WiFi connection with support for STA and AP modes.
 *
 * This module encapsulates all logic of WiFi connection:
 *
 * ## STA (Station) mode
 * Pico connects to an existing WiFi network using configurable
 * SSID and password. If connection fails within timeout_ms,
 * it automatically switches to AP mode.
 *
 * ## AP (Access Point) mode
 * Pico creates its own WiFi hotspot (default: "SplitFlap-Setup").
 * User connects to this hotspot and via Web UI enters
 * credentials for their home WiFi. After saving, Pico restarts
 * and connects in STA mode.
 *
 * ## Automatic reconnect
 * In STA mode, module periodically checks connection state.
 * If disconnected, it attempts to reconnect.
 *
 * @note WiFi chip CYW43439 on Pico 2 W is controlled via
 *       pico_cyw43_arch library. We use threadsafe_background
 *       variant, which processes WiFi events in background.
 */

#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include <cstdint>

// ============================================================================
// --- WIFI STATES ---
// ============================================================================

/**
 * @brief WiFi connection states.
 */
enum WiFiState : uint8_t {
    WIFI_STATE_INIT         = 0, ///< Uninitialized
    WIFI_STATE_CONNECTING   = 1, ///< Connecting in progress (STA)
    WIFI_STATE_CONNECTED    = 2, ///< Connected to WiFi (STA)
    WIFI_STATE_AP_ACTIVE    = 3, ///< AP mode active
    WIFI_STATE_DISCONNECTED = 4, ///< Disconnected (reconnect pending)
    WIFI_STATE_ERROR        = 5  ///< Initialization error
};

// ============================================================================
// --- WIFI MANAGER API ---
// ============================================================================

/**
 * @brief Initializes WiFi manager and starts connection.
 *
 * According to configuration it either:
 * - Attempts to connect to WiFi (STA mode)
 * - Creates a hotspot (AP mode)
 *
 * @return true if initialization was successful
 */
bool wifi_manager_init();

/**
 * @brief Periodic update of WiFi manager.
 *
 * Checks connection state and performs reconnect if necessary.
 * Should be called in main loop (once a second is enough).
 */
void wifi_manager_update();

/**
 * @brief Returns current WiFi state.
 *
 * @return WiFiState
 */
WiFiState wifi_manager_get_state();

/**
 * @brief Returns IP address as string.
 *
 * @return IP address (e.g., "192.168.1.100") or "0.0.0.0" if not connected
 */
const char* wifi_manager_get_ip();

/**
 * @brief Checks if WiFi is connected (STA) or AP is active.
 *
 * @return true if network is available
 */
bool wifi_manager_is_network_available();

/**
 * @brief Forces switch to AP mode.
 */
void wifi_manager_start_ap();

/**
 * @brief Attempts to reconnect in STA mode.
 */
void wifi_manager_reconnect();

/**
 * @brief Applies the configured WiFi power-save level (wifi_power_save).
 *
 * Called automatically on connect; call again after a config change.
 */
void wifi_manager_apply_power_save();

#endif // WIFI_MANAGER_H
