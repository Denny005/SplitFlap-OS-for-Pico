/**
 * @file mqtt_client.cpp
 * @brief Implementation of MQTT client via lwIP MQTT library.
 *
 * Uses lwIP MQTT API (apps/mqtt):
 * - mqtt_client_new() — creates client
 * - mqtt_client_connect() — connects to broker
 * - mqtt_subscribe() — subscribes to topic
 * - mqtt_publish() — publishes message
 *
 * Callback flow:
 * 1. mqtt_connection_cb — called on connect/disconnect
 * 2. mqtt_incoming_publish_cb — called on incoming message (header)
 * 3. mqtt_incoming_data_cb — called on incoming message data
 */

#include "mqtt_client.h"
#include "../config/config_manager.h"
#include "../display/show_controller.h"
#include "../network/show_request.h"
#include "../network/wifi_manager.h"
#include "../ipc.h"
#include "pico/stdlib.h"
#include "lwip/apps/mqtt.h"
#include "lwip/dns.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>

// ============================================================================
// --- INTERNAL STATE ---
// ============================================================================

/** MQTT client instance */
static mqtt_client_t* g_mqtt_client = nullptr;

/** Connection state */
static bool g_mqtt_connected = false;
static bool g_mqtt_initialized = false;

/** Buffer for incoming messages — a multi-screen show JSON can be ~1 KB */
static char g_mqtt_incoming_data[1024];
static int g_mqtt_incoming_len = 0;

/** Timing */
static uint32_t g_mqtt_last_reconnect_ms = 0;
static uint32_t g_mqtt_last_publish_ms = 0;

/** Intervals */
#define MQTT_RECONNECT_INTERVAL_MS  10000
#define MQTT_PUBLISH_INTERVAL_MS    30000

/** Resolved broker IP */
static ip_addr_t g_broker_ip;
static bool g_broker_resolved = false;

extern uint8_t g_num_active_digits;

// ============================================================================
// --- MQTT CALLBACKS ---
// ============================================================================

/**
 * @brief Callback for incoming MQTT message data.
 *
 * Data can come in multiple fragments. We accumulate in buffer.
 */
static void mqtt_incoming_data_cb(void* arg, const u8_t* data, u16_t len, u8_t flags) {
    int space = sizeof(g_mqtt_incoming_data) - g_mqtt_incoming_len - 1;
    if (len > space) len = space;
    memcpy(g_mqtt_incoming_data + g_mqtt_incoming_len, data, len);
    g_mqtt_incoming_len += len;

    // If message is complete (flags & MQTT_DATA_FLAG_LAST)
    if (flags & MQTT_DATA_FLAG_LAST) {
        g_mqtt_incoming_data[g_mqtt_incoming_len] = '\0';
        printf("[MQTT] Message received: \"%s\"\n", g_mqtt_incoming_data);

        // Same JSON command grammar as UDP/HTTP (see show_request.h);
        // the result is published to the status topic
        char response[384];
        show_request_handle_json(g_mqtt_incoming_data, g_mqtt_incoming_len,
                                 response, sizeof(response));
        mqtt_client_publish(response);

        g_mqtt_incoming_len = 0;
    }
}

/**
 * @brief Callback for incoming MQTT publish (header).
 *
 * Resets buffer for new message.
 */
static void mqtt_incoming_publish_cb(void* arg, const char* topic, u32_t tot_len) {
    printf("[MQTT] Incoming publish on topic: %s (%u bytes)\n", topic, (unsigned)tot_len);
    g_mqtt_incoming_len = 0;
}

/**
 * @brief Callback for subscribe request.
 */
static void mqtt_sub_request_cb(void* arg, err_t result) {
    if (result == ERR_OK) {
        printf("[MQTT] Subscribe successful\n");
    } else {
        printf("[MQTT] Subscribe failed: %d\n", result);
    }
}

/**
 * @brief Publishes a retained Home Assistant MQTT discovery config.
 *
 * Creates a "text" entity in HA: typing into it sends our {"cmd":"text"}
 * command; the entity state mirrors the "text" field of the status JSON
 * published on the status topic. unique_id derives from the client id so
 * several displays can coexist on one broker.
 */
static void mqtt_publish_ha_discovery(mqtt_client_t* client) {
    SystemConfig* cfg = config_manager_get();

    char topic[96];
    snprintf(topic, sizeof(topic), "homeassistant/text/%s/config",
             cfg->protocols.mqtt_client_id);

    static char payload[512];
    snprintf(payload, sizeof(payload),
        "{\"name\":\"Split-Flap Display\",\"unique_id\":\"%s_text\","
        "\"command_topic\":\"%s\",\"state_topic\":\"%s\","
        "\"command_template\":"
        "\"{\\\"cmd\\\":\\\"text\\\",\\\"text\\\":\\\"{{ value }}\\\"}\","
        "\"value_template\":\"{{ value_json.text }}\","
        "\"max\":64,\"icon\":\"mdi:alphabetical-variant\"}",
        cfg->protocols.mqtt_client_id,
        cfg->protocols.mqtt_topic_sub,
        cfg->protocols.mqtt_topic_pub);

    err_t err = mqtt_publish(client, topic, payload, strlen(payload),
                             0, 1 /* retain */, nullptr, nullptr);
    printf("[MQTT] HA discovery %s (%s)\n",
           err == ERR_OK ? "published" : "publish FAILED", topic);
}

/**
 * @brief Callback for connection status.
 */
static void mqtt_connection_cb(mqtt_client_t* client, void* arg,
                                 mqtt_connection_status_t status) {
    if (status == MQTT_CONNECT_ACCEPTED) {
        g_mqtt_connected = true;
        printf("[MQTT] Connected to broker!\n");

        // Subscribe to command topic
        SystemConfig* cfg = config_manager_get();
        mqtt_subscribe(client, cfg->protocols.mqtt_topic_sub, 0,
                      mqtt_sub_request_cb, nullptr);

        // Announce to Home Assistant (opt-in)
        if (cfg->ha_discovery) {
            mqtt_publish_ha_discovery(client);
        }
    } else {
        g_mqtt_connected = false;
        printf("[MQTT] Disconnected from broker (status=%d)\n", (int)status);
    }
}

/**
 * @brief DNS callback for broker resolve.
 */
static void mqtt_dns_callback(const char* name, const ip_addr_t* addr, void* arg) {
    if (addr) {
        g_broker_ip = *addr;
        g_broker_resolved = true;
        printf("[MQTT] Broker DNS: %s -> %s\n", name, ipaddr_ntoa(addr));
    } else {
        printf("[MQTT] Broker DNS failed: %s\n", name);
    }
}

// ============================================================================
// --- CONNECTING TO BROKER ---
// ============================================================================

/**
 * @brief Attempts to connect to MQTT broker.
 */
static void mqtt_do_connect() {
    if (!g_mqtt_client || !g_broker_resolved) return;

    SystemConfig* cfg = config_manager_get();

    struct mqtt_connect_client_info_t ci;
    memset(&ci, 0, sizeof(ci));
    ci.client_id = cfg->protocols.mqtt_client_id;
    ci.client_user = cfg->protocols.mqtt_user[0] ? cfg->protocols.mqtt_user : nullptr;
    ci.client_pass = cfg->protocols.mqtt_password[0] ? cfg->protocols.mqtt_password : nullptr;
    ci.keep_alive = 60;

    printf("[MQTT] Connecting to %s:%d...\n",
           ipaddr_ntoa(&g_broker_ip), cfg->protocols.mqtt_port);

    err_t err = mqtt_client_connect(g_mqtt_client, &g_broker_ip,
                                     cfg->protocols.mqtt_port,
                                     mqtt_connection_cb, nullptr, &ci);
    if (err != ERR_OK) {
        printf("[MQTT] Connection error: %d\n", err);
    }
}

// ============================================================================
// --- MQTT CLIENT API — IMPLEMENTATION ---
// ============================================================================

bool mqtt_client_start() {
    SystemConfig* cfg = config_manager_get();

    if (!cfg->protocols.mqtt_enabled || cfg->protocols.mqtt_broker[0] == '\0') {
        printf("[MQTT] MQTT is disabled or broker not configured\n");
        return false;
    }

    // Create MQTT client — reuse an existing instance on restart
    // (lwIP has no public mqtt_client free in older releases, so allocating
    // a new one on every start would leak)
    if (!g_mqtt_client) {
        g_mqtt_client = mqtt_client_new();
    }
    if (!g_mqtt_client) {
        printf("[MQTT] ERROR: Cannot create MQTT client!\n");
        return false;
    }

    // Set callback for incoming messages
    mqtt_set_inpub_callback(g_mqtt_client, mqtt_incoming_publish_cb,
                            mqtt_incoming_data_cb, nullptr);

    // DNS resolve of broker — always re-resolve, the address may have changed
    g_broker_resolved = false;
    err_t err = dns_gethostbyname(cfg->protocols.mqtt_broker, &g_broker_ip,
                                  mqtt_dns_callback, nullptr);
    if (err == ERR_OK) {
        g_broker_resolved = true;
        mqtt_do_connect();
    } else if (err == ERR_INPROGRESS) {
        printf("[MQTT] DNS resolve in progress for: %s\n", cfg->protocols.mqtt_broker);
    } else {
        printf("[MQTT] DNS error: %d\n", err);
        return false;
    }

    g_mqtt_initialized = true;
    g_mqtt_last_reconnect_ms = to_ms_since_boot(get_absolute_time());
    g_mqtt_last_publish_ms = 0;

    printf("[MQTT] Client initialized\n");
    return true;
}

void mqtt_client_stop() {
    if (g_mqtt_client && g_mqtt_connected) {
        mqtt_disconnect(g_mqtt_client);
    }
    // The client instance is kept and reused by the next mqtt_client_start()
    g_mqtt_connected = false;
    g_mqtt_initialized = false;
    printf("[MQTT] Client stopped\n");
}

void mqtt_client_update() {
    if (!g_mqtt_initialized) return;

    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    // Reconnect if disconnected
    if (!g_mqtt_connected && g_broker_resolved) {
        if ((now_ms - g_mqtt_last_reconnect_ms) >= MQTT_RECONNECT_INTERVAL_MS) {
            g_mqtt_last_reconnect_ms = now_ms;
            mqtt_do_connect();
        }
    }

    // Periodically if DNS resolved but not yet connected
    if (!g_mqtt_connected && !g_broker_resolved) {
        SystemConfig* cfg = config_manager_get();
        if ((now_ms - g_mqtt_last_reconnect_ms) >= MQTT_RECONNECT_INTERVAL_MS) {
            g_mqtt_last_reconnect_ms = now_ms;
            dns_gethostbyname(cfg->protocols.mqtt_broker, &g_broker_ip,
                              mqtt_dns_callback, nullptr);
        }
    }

    // Periodic status publishing
    if (g_mqtt_connected && (now_ms - g_mqtt_last_publish_ms) >= MQTT_PUBLISH_INTERVAL_MS) {
        g_mqtt_last_publish_ms = now_ms;

        char status[384];
        show_request_build_status(status, sizeof(status));
        mqtt_client_publish(status);
    }
}

bool mqtt_client_is_connected() {
    return g_mqtt_connected;
}

bool mqtt_client_is_initialized() {
    return g_mqtt_initialized;
}

void mqtt_client_publish(const char* message) {
    if (!g_mqtt_client || !g_mqtt_connected) return;

    SystemConfig* cfg = config_manager_get();
    err_t err = mqtt_publish(g_mqtt_client, cfg->protocols.mqtt_topic_pub,
                             message, strlen(message), 0, 0, nullptr, nullptr);
    if (err != ERR_OK) {
        printf("[MQTT] Publish error: %d\n", err);
    }
}
