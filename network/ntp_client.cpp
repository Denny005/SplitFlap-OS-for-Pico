/**
 * @file ntp_client.cpp
 * @brief Implementation of SNTP client for time synchronization.
 *
 * NTP packet (48 bytes):
 * - Byte 0: LI=0, Version=4, Mode=3 (client) → 0x23
 * - Bytes 40-43: Transmit Timestamp (seconds since 1900-01-01)
 *
 * NTP epoch starts 1.1.1900, Unix epoch 1.1.1970.
 * Difference: 2208988800 seconds.
 *
 * Communication is done via lwIP UDP API:
 * 1. Create UDP PCB
 * 2. DNS resolve NTP server
 * 3. Send NTP request
 * 4. Receive response (callback)
 * 5. Extract timestamp
 */

#include "ntp_client.h"
#include "../network/wifi_manager.h"
#include "pico/stdlib.h"
#include "lwip/udp.h"
#include "lwip/dns.h"
#include <cstdio>
#include <cstring>

// ============================================================================
// --- CONSTANTS ---
// ============================================================================

/** NTP port */
#define NTP_PORT 123

/** Difference between NTP epoch (1900) and Unix epoch (1970) */
#define NTP_EPOCH_OFFSET 2208988800UL

/** NTP packet size */
#define NTP_PACKET_SIZE 48

// ============================================================================
// --- INTERNAL STATE ---
// ============================================================================

/** UDP PCB for NTP communication */
static struct udp_pcb* g_ntp_pcb = nullptr;

/** NTP server IP address (after DNS resolve) */
static ip_addr_t g_ntp_server_ip;
static bool g_dns_resolved = false;

/** Synchronization time */
static uint32_t g_ntp_epoch = 0;           ///< Epoch time from NTP
static uint32_t g_ntp_received_ms = 0;     ///< Local receive time
static bool g_ntp_synced = false;          ///< Whether time was synchronized

/** Timing */
static uint32_t g_last_sync_ms = 0;       ///< Time of last attempt
static bool g_sync_pending = false;        ///< Waiting for response
static uint32_t g_last_dns_ms = 0;         ///< Time of last DNS attempt

// ============================================================================
// --- CALLBACK FUNCTIONS ---
// ============================================================================

/**
 * @brief DNS resolve callback.
 *
 * Called by lwIP stack after DNS resolution completes.
 */
static void ntp_dns_callback(const char* name, const ip_addr_t* addr, void* arg) {
    if (addr) {
        g_ntp_server_ip = *addr;
        g_dns_resolved = true;
        printf("[NTP] DNS resolve: %s -> %s\n", name, ipaddr_ntoa(addr));
    } else {
        printf("[NTP] DNS resolve failed for: %s\n", name);
        g_dns_resolved = false;
    }
}

/**
 * @brief UDP receive callback for NTP response.
 *
 * Parses NTP packet and extracts timestamp.
 *
 * @param arg    User argument (unused)
 * @param pcb    UDP PCB
 * @param p      Received packet (pbuf)
 * @param addr   Sender IP address
 * @param port   Sender port
 */
static void ntp_recv_callback(void* arg, struct udp_pcb* pcb, struct pbuf* p,
                               const ip_addr_t* addr, u16_t port) {
    if (!p || p->tot_len < NTP_PACKET_SIZE) {
        if (p) pbuf_free(p);
        return;
    }

    uint8_t buffer[NTP_PACKET_SIZE];
    pbuf_copy_partial(p, buffer, NTP_PACKET_SIZE, 0);
    pbuf_free(p);

    // Extract Transmit Timestamp (bytes 40-43, big-endian)
    uint32_t ntp_time = ((uint32_t)buffer[40] << 24) |
                        ((uint32_t)buffer[41] << 16) |
                        ((uint32_t)buffer[42] << 8)  |
                        ((uint32_t)buffer[43]);

    // Convert from NTP epoch to Unix epoch
    g_ntp_epoch = ntp_time - NTP_EPOCH_OFFSET;
    g_ntp_received_ms = to_ms_since_boot(get_absolute_time());
    g_ntp_synced = true;
    g_sync_pending = false;

    printf("[NTP] Time synchronized: epoch=%u\n", g_ntp_epoch);
}

// ============================================================================
// --- SENDING NTP REQUEST ---
// ============================================================================

/**
 * @brief Sends NTP request packet to server.
 */
static void ntp_send_request() {
    if (!g_ntp_pcb || !g_dns_resolved) return;

    // Create NTP request packet
    struct pbuf* p = pbuf_alloc(PBUF_TRANSPORT, NTP_PACKET_SIZE, PBUF_RAM);
    if (!p) return;

    uint8_t* buf = (uint8_t*)p->payload;
    memset(buf, 0, NTP_PACKET_SIZE);
    buf[0] = 0x23; // LI=0, Version=4, Mode=3 (client)

    // Send
    err_t err = udp_sendto(g_ntp_pcb, p, &g_ntp_server_ip, NTP_PORT);
    pbuf_free(p);

    if (err == ERR_OK) {
        g_sync_pending = true;
        g_last_sync_ms = to_ms_since_boot(get_absolute_time());
        printf("[NTP] Request sent\n");
    } else {
        printf("[NTP] Send error: %d\n", err);
    }
}

// ============================================================================
// --- NTP CLIENT API — IMPLEMENTATION ---
// ============================================================================

void ntp_client_init() {
    printf("[NTP] Initializing NTP client...\n");

    // Create UDP PCB
    g_ntp_pcb = udp_new();
    if (!g_ntp_pcb) {
        printf("[NTP] ERROR: Cannot create UDP PCB!\n");
        return;
    }

    // Set receive callback
    udp_recv(g_ntp_pcb, ntp_recv_callback, nullptr);

    // Start DNS resolve
    err_t err = dns_gethostbyname(NTP_DEFAULT_SERVER, &g_ntp_server_ip, ntp_dns_callback, nullptr);
    if (err == ERR_OK) {
        // DNS was resolved from cache
        g_dns_resolved = true;
        printf("[NTP] DNS from cache: %s\n", ipaddr_ntoa(&g_ntp_server_ip));
    } else if (err == ERR_INPROGRESS) {
        printf("[NTP] DNS resolve in progress...\n");
    } else {
        printf("[NTP] DNS error: %d\n", err);
    }

    g_last_sync_ms = 0; // Force first synchronization
    g_last_dns_ms = to_ms_since_boot(get_absolute_time());
}

void ntp_client_update() {
    // If we have no network, do nothing
    if (!wifi_manager_is_network_available()) return;

    uint32_t now_ms = to_ms_since_boot(get_absolute_time());

    // DNS not resolved yet (initial resolve failed, e.g. the device booted
    // in AP mode without internet) — retry periodically instead of giving
    // up until reboot. Runs under the lwIP lock (see protocol_manager).
    if (!g_dns_resolved) {
        if ((now_ms - g_last_dns_ms) >= NTP_RETRY_INTERVAL_MS) {
            g_last_dns_ms = now_ms;
            err_t err = dns_gethostbyname(NTP_DEFAULT_SERVER, &g_ntp_server_ip,
                                          ntp_dns_callback, nullptr);
            if (err == ERR_OK) {
                g_dns_resolved = true;
                printf("[NTP] DNS from cache: %s\n", ipaddr_ntoa(&g_ntp_server_ip));
            }
        }
        return;
    }

    // If we are waiting for response and > 5 seconds elapsed, timeout
    if (g_sync_pending && (now_ms - g_last_sync_ms) > 5000) {
        printf("[NTP] Timeout - no response\n");
        g_sync_pending = false;
    }

    // Determine interval for next synchronization
    uint32_t interval = g_ntp_synced ? NTP_SYNC_INTERVAL_MS : NTP_RETRY_INTERVAL_MS;

    // If interval elapsed (or first run), synchronize
    if (!g_sync_pending && (now_ms - g_last_sync_ms) >= interval) {
        ntp_send_request();
    }
}

uint32_t ntp_get_epoch() {
    if (!g_ntp_synced) return 0;

    // Calculate current time from saved epoch + elapsed time
    uint32_t elapsed_s = (to_ms_since_boot(get_absolute_time()) - g_ntp_received_ms) / 1000;
    return g_ntp_epoch + elapsed_s;
}

bool ntp_is_synced() {
    return g_ntp_synced;
}
