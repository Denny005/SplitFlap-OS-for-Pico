/**
 * @file mqtt_client.h
 * @brief MQTT client for IoT integration of split-flap display.
 *
 * Implements MQTT client via lwIP MQTT library. Allows
 * controlling display from MQTT broker (e.g., Mosquitto, HiveMQ)
 * and publishing display status.
 *
 * ## Subscribe Topics
 *
 * Client subscribes to topic `splitflap/command` (configurable).
 * Messages are JSON commands in the shared show grammar (see
 * show_request.h) — the same format as UDP and POST /api/show:
 * ```json
 * {"cmd":"text","text":"HELLO"}
 * {"name":"goal","lifetime":"once","screens":1,"s0_type":"text","s0_text":"GOAL!","s0_dur":5}
 * {"cmd":"score","dl":1,"dr":0}
 * ```
 *
 * ## Publish Topics
 *
 * The command result and a periodic status are published on
 * `splitflap/status`:
 * ```json
 * {"status":"ok","ip":"...","text":"HELLO","show":"boot","stack":1,"score":[0,0],"digits":2,"ntp":true}
 * ```
 *
 * ## Reconnect
 *
 * On connection loss with broker, it automatically attempts
 * to reconnect every 10 seconds.
 *
 * @note lwIP contains built-in MQTT library (apps/mqtt).
 *       It is simple but functional for our needs.
 */

#ifndef MQTT_CLIENT_H
#define MQTT_CLIENT_H

#include <cstdint>

// ============================================================================
// --- MQTT CLIENT API ---
// ============================================================================

/**
 * @brief Initializes and starts MQTT client.
 *
 * Attempts to connect to configured broker.
 *
 * @return true if initialization was successful
 */
bool mqtt_client_start();

/**
 * @brief Stops MQTT client and disconnects from broker.
 */
void mqtt_client_stop();

/**
 * @brief Periodic update of MQTT client.
 *
 * Checks connection state, performs reconnect and publishes status.
 * Call in main loop.
 */
void mqtt_client_update();

/**
 * @brief Checks if MQTT client is connected to broker.
 *
 * @return true if connected
 */
bool mqtt_client_is_connected();

/**
 * @brief Checks if MQTT client is started (may still be reconnecting).
 *
 * Use this — not mqtt_client_is_connected() — to decide whether the client
 * needs to be started; a temporarily disconnected client reconnects on its
 * own and must not be started again.
 *
 * @return true if mqtt_client_start() succeeded and stop was not called
 */
bool mqtt_client_is_initialized();

/**
 * @brief Publishes message to configured topic.
 *
 * @param message  Message text
 */
void mqtt_client_publish(const char* message);

#endif // MQTT_CLIENT_H
