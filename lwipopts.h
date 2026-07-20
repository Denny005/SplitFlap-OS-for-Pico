/**
 * @file lwipopts.h
 * @brief lwIP network stack configuration for the Split-Flap display.
 *
 * This file defines the lwIP stack parameters specific to the
 * Raspberry Pi Pico 2 W. The settings are optimized for:
 * - HTTP server (Web UI, REST API)
 * - UDP server (command reception)
 * - MQTT client (IoT integration)
 * - NTP client (time synchronization)
 * - DNS resolver (for MQTT and NTP)
 *
 * @note lwIP runs in "NO_SYS" mode (no operating system).
 *       All network operations are callback-based and non-blocking.
 *
 * @warning Increasing the buffers (MEM_SIZE, PBUF_POOL_SIZE) directly
 *          affects RAM usage. The Pico 2 W has 520 KB of SRAM.
 */

#ifndef _LWIPOPTS_H
#define _LWIPOPTS_H

// C++ support
#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// --- BASE SETTINGS (no external OS) ---
// ============================================================================

/** Bare-metal mode — no operating system */
#define NO_SYS                      1

#define LWIP_SOCKET                 0
#define LWIP_NETCONN                0

/** Optimization: a single pbuf per outgoing packet */
#define LWIP_NETIF_TX_SINGLE_PBUF   1

// ============================================================================
// --- ENABLED PROTOCOLS ---
// ============================================================================

/** IPv4 — base network protocol */
#define LWIP_IPV4                   1

/** TCP — for the HTTP server */
#define LWIP_TCP                    1

/** ICMP — for ping (diagnostics) */
#define LWIP_ICMP                   1

/** UDP — for the NTP client and UDP server */
#define LWIP_UDP                    1

/** DHCP — automatic IP address acquisition */
#define LWIP_DHCP                   1

/** ARP — IP to MAC address resolution */
#define LWIP_ARP                    1

/** Ethernet — for the WiFi interface */
#define LWIP_ETHERNET               1

/** DNS — to resolve the MQTT broker and NTP server */
#define LWIP_DNS                    1

/** Number of DNS servers (1 from DHCP + 1 fallback) */
#define DNS_MAX_SERVERS             2

// ============================================================================
// --- mDNS (splitflap.local) ---
// ============================================================================

/** mDNS responder — the device is reachable as http://splitflap.local */
#define LWIP_MDNS_RESPONDER         1

/** IGMP is required for multicast (mDNS runs on 224.0.0.251) */
#define LWIP_IGMP                   1

/** mDNS requires the extended netif status callback */
#define LWIP_NETIF_EXT_STATUS_CALLBACK 1

/** One advertised service (_http) */
#define MDNS_MAX_SERVICES           1

/**
 * Pool of sys_timeout entries. The default LWIP_NUM_SYS_TIMEOUT_INTERNAL
 * formula does NOT account for the mDNS responder — it allocates several
 * timeouts dynamically during probe/announce and for delayed responses.
 * Without headroom the pool runs dry and the next allocation (e.g. the
 * NTP client's DNS timer) panics with
 * "sys_timeout: timeout != NULL, pool MEMP_SYS_TIMEOUT is empty".
 * One entry is ~16 B, so the headroom is cheap.
 */
#define MEMP_NUM_SYS_TIMEOUT        (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 8)

// ============================================================================
// --- MQTT SUPPORT ---
// ============================================================================

/** Enable the built-in MQTT client (lwip/apps/mqtt) */
#define LWIP_MQTT                   1

/** Maximum outgoing MQTT message size (HA discovery payload is ~400 B) */
#define MQTT_OUTPUT_RINGBUF_SIZE    1024

/** Maximum received MQTT message size */
#define MQTT_VAR_HEADER_BUFFER_LEN  128

// ============================================================================
// --- MEMORY SETTINGS ---
// ============================================================================

/** 4-byte memory alignment (ARM architecture) */
#define MEM_ALIGNMENT               4

/** lwIP heap size [bytes] */
#define MEM_SIZE                    8000

/** Maximum number of TCP segments in the outgoing queue */
#define MEMP_NUM_TCP_SEG            32

/** Maximum number of queued ARP entries */
#define MEMP_NUM_ARP_QUEUE          10

/** Number of pbuf buffers in the pool (for incoming data) */
#define PBUF_POOL_SIZE              24

/** Maximum number of ARP table entries */
#define LWIP_ARP_NUM_ENTRIES        10

/** Client-data slots per network interface (+1 for the mDNS responder) */
#define LWIP_NUM_NETIF_CLIENT_DATA  2

// ============================================================================
// --- TCP PARAMETERS ---
// ============================================================================

/** Maximum Segment Size — standard Ethernet MTU */
#define TCP_MSS                     1460

/** TCP receive window (buffer size for incoming data) */
#define TCP_WND                     (8 * TCP_MSS)

/** TCP send buffer */
#define TCP_SND_BUF                 (8 * TCP_MSS)

/** TCP send queue (number of segments) */
#define TCP_SND_QUEUELEN            ((4 * (TCP_SND_BUF) + (TCP_MSS - 1)) / (TCP_MSS))

/** Maximum number of simultaneous TCP connections */
#define MEMP_NUM_TCP_PCB            8

/** Maximum number of listening TCP sockets */
#define MEMP_NUM_TCP_PCB_LISTEN     4

// ============================================================================
// --- UDP PARAMETERS ---
// ============================================================================

/** Maximum number of simultaneous UDP sockets (+2 for mDNS/IGMP) */
#define MEMP_NUM_UDP_PCB            8

#ifdef __cplusplus
}
#endif

#endif // _LWIPOPTS_H
