/**
 * @file wifi_manager.cpp
 * @brief Implementation of WiFi manager with STA/AP modes and built-in DHCP
 * server.
 *
 * ## STA mode
 * 1. Initialize CYW43 arch (WiFi chip)
 * 2. Enable STA mode
 * 3. Attempt to connect with timeout (15 s)
 * 4. If successful: save IP, state = CONNECTED
 * 5. If unsuccessful: switch to AP mode
 *
 * ## AP mode
 * 1. Enable AP with configurable SSID
 * 2. Set static IP 192.168.4.1 on AP interface
 * 3. Start minimal DHCP server (assigns IP 192.168.4.2+)
 * 4. Web UI is accessible at 192.168.4.1
 *
 * ## Why do we need a custom DHCP server?
 * CYW43 driver creates a WiFi AP, but does not provide DHCP.
 * Without a DHCP server, a client sees the network, connects, but never
 * gets an IP address → cannot communicate.
 *
 * ## Reconnect (STA mode)
 * - State check every 5 seconds
 * - If disconnected: attempt to reconnect (max 5 attempts)
 * - After exhausting attempts: switch to AP
 */

#include "wifi_manager.h"
#include "../config/config_manager.h"
#include "lwip/ip4_addr.h"
#include "lwip/netif.h"
#include "lwip/udp.h"
#include "lwip/apps/mdns.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include <cstdio>
#include <cstring>

// ============================================================================
// --- INTERNAL STATE ---
// ============================================================================

/** Current WiFi state */
static WiFiState g_wifi_state = WIFI_STATE_INIT;

/** IP address as string */
static char g_ip_address[16] = "0.0.0.0";

/** Time of last connection check */
static uint32_t g_last_check_ms = 0;

/** Number of failed reconnect attempts */
static uint8_t g_reconnect_attempts = 0;

/** Start time of the current async reconnect attempt [ms] */
static uint32_t g_connect_start_ms = 0;

/** Connection check interval [ms] */
#define WIFI_CHECK_INTERVAL_MS 5000

/** Maximum number of connection attempts (init + reconnect) before switching to
 * AP */
#define WIFI_MAX_ATTEMPTS 5

/** Connection timeout in STA mode [ms] */
#define WIFI_CONNECT_TIMEOUT_MS 20000

// ============================================================================
// --- MINIMAL DHCP SERVER FOR AP MODE ---
// ============================================================================
//
// Implements the smallest possible DHCP server capable of assigning
// IP addresses to one or several clients. Supports:
// - DHCPDISCOVER → DHCPOFFER
// - DHCPREQUEST  → DHCPACK
//
// IP pool: 192.168.4.2 — 192.168.4.10
// Lease time: 24 hours
// DNS: 8.8.8.8 (Google, but Pico doesn't have NAT, so not functional)
//

/** DHCP ports */
#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68

/** DHCP magic cookie */
#define DHCP_MAGIC_COOKIE 0x63825363

/** DHCP message types */
#define DHCP_DISCOVER 1
#define DHCP_OFFER 2
#define DHCP_REQUEST 3
#define DHCP_ACK 5

/** DHCP option codes */
#define DHCP_OPT_SUBNET 1
#define DHCP_OPT_ROUTER 3
#define DHCP_OPT_DNS 6
#define DHCP_OPT_LEASE_TIME 51
#define DHCP_OPT_MSG_TYPE 53
#define DHCP_OPT_SERVER_ID 54
#define DHCP_OPT_END 255

/** AP network configuration */
#define AP_IP_BYTE0 192
#define AP_IP_BYTE1 168
#define AP_IP_BYTE2 4
#define AP_IP_BYTE3 1
#define AP_POOL_START 2
#define AP_POOL_END 10
#define AP_LEASE_TIME 86400 // 24 hours [s]

/** DHCP server UDP PCB */
static struct udp_pcb *g_dhcp_pcb = nullptr;

/** Next assigned IP address (rotating pool) */
static uint8_t g_dhcp_next_ip = AP_POOL_START;

/**
 * @brief Finds DHCP option in data.
 *
 * @param options  Pointer to start of options (after magic cookie)
 * @param opt_len  Data length
 * @param code     Option code to find
 * @return         Pointer to option value (after length byte), or NULL
 */
static const uint8_t *dhcp_find_option(const uint8_t *options, int opt_len,
                                       uint8_t code) {
  int i = 0;
  while (i < opt_len) {
    uint8_t opt_code = options[i];
    if (opt_code == DHCP_OPT_END)
      break;
    if (opt_code == 0) {
      i++;
      continue;
    } // Padding
    if (i + 1 >= opt_len)
      break;
    uint8_t opt_size = options[i + 1];
    if (opt_code == code)
      return &options[i + 2];
    i += 2 + opt_size;
  }
  return nullptr;
}

/**
 * @brief Callback for incoming DHCP packet.
 *
 * Parses DHCP message, generates response (OFFER or ACK).
 */
static void dhcp_server_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p,
                             const ip_addr_t *addr, u16_t port) {
  if (!p || p->tot_len < 240) {
    if (p)
      pbuf_free(p);
    return;
  }

  // Load DHCP message to buffer
  uint8_t buf[576];
  int len = (p->tot_len < (int)sizeof(buf)) ? p->tot_len : (int)sizeof(buf);
  pbuf_copy_partial(p, buf, len, 0);
  pbuf_free(p);

  // Verify: op=1 (request), htype=1 (Ethernet), hlen=6
  if (buf[0] != 1 || buf[1] != 1 || buf[2] != 6)
    return;

  // Verify magic cookie (bytes 236-239)
  uint32_t cookie = ((uint32_t)buf[236] << 24) | ((uint32_t)buf[237] << 16) |
                    ((uint32_t)buf[238] << 8) | buf[239];
  if (cookie != DHCP_MAGIC_COOKIE)
    return;

  // Find DHCP message type (option 53)
  const uint8_t *msg_type =
      dhcp_find_option(&buf[240], len - 240, DHCP_OPT_MSG_TYPE);
  if (!msg_type)
    return;

  uint8_t dhcp_type = *msg_type;
  uint8_t response_type;

  if (dhcp_type == DHCP_DISCOVER) {
    response_type = DHCP_OFFER;
    printf("[DHCP] DISCOVER od %02X:%02X:%02X:%02X:%02X:%02X\n", buf[28],
           buf[29], buf[30], buf[31], buf[32], buf[33]);
  } else if (dhcp_type == DHCP_REQUEST) {
    response_type = DHCP_ACK;
    printf("[DHCP] REQUEST od %02X:%02X:%02X:%02X:%02X:%02X\n", buf[28],
           buf[29], buf[30], buf[31], buf[32], buf[33]);
  } else {
    return; // Ignore other types
  }

  // --- Build response ---
  uint8_t reply[300];
  memset(reply, 0, sizeof(reply));

  // BOOTP header
  reply[0] = 2; // op = BOOTREPLY
  reply[1] = 1; // htype = Ethernet
  reply[2] = 6; // hlen
  reply[3] = 0; // hops

  // Copy xid (transaction ID) — bytes 4-7
  memcpy(&reply[4], &buf[4], 4);

  // flags — copy from request
  memcpy(&reply[10], &buf[10], 2);

  // yiaddr — assigned IP address to client
  reply[16] = AP_IP_BYTE0;
  reply[17] = AP_IP_BYTE1;
  reply[18] = AP_IP_BYTE2;
  reply[19] = g_dhcp_next_ip;

  // siaddr — Server IP
  reply[20] = AP_IP_BYTE0;
  reply[21] = AP_IP_BYTE1;
  reply[22] = AP_IP_BYTE2;
  reply[23] = AP_IP_BYTE3;

  // chaddr — copy client MAC (bytes 28-43)
  memcpy(&reply[28], &buf[28], 16);

  // Magic cookie
  reply[236] = 0x63;
  reply[237] = 0x82;
  reply[238] = 0x53;
  reply[239] = 0x63;

  // --- DHCP Options ---
  int opt_pos = 240;

  // Option 53: Message Type
  reply[opt_pos++] = DHCP_OPT_MSG_TYPE;
  reply[opt_pos++] = 1;
  reply[opt_pos++] = response_type;

  // Option 54: Server Identifier
  reply[opt_pos++] = DHCP_OPT_SERVER_ID;
  reply[opt_pos++] = 4;
  reply[opt_pos++] = AP_IP_BYTE0;
  reply[opt_pos++] = AP_IP_BYTE1;
  reply[opt_pos++] = AP_IP_BYTE2;
  reply[opt_pos++] = AP_IP_BYTE3;

  // Option 51: Lease Time
  reply[opt_pos++] = DHCP_OPT_LEASE_TIME;
  reply[opt_pos++] = 4;
  reply[opt_pos++] = (AP_LEASE_TIME >> 24) & 0xFF;
  reply[opt_pos++] = (AP_LEASE_TIME >> 16) & 0xFF;
  reply[opt_pos++] = (AP_LEASE_TIME >> 8) & 0xFF;
  reply[opt_pos++] = AP_LEASE_TIME & 0xFF;

  // Option 1: Subnet Mask
  reply[opt_pos++] = DHCP_OPT_SUBNET;
  reply[opt_pos++] = 4;
  reply[opt_pos++] = 255;
  reply[opt_pos++] = 255;
  reply[opt_pos++] = 255;
  reply[opt_pos++] = 0;

  // Option 3: Router (gateway = AP IP)
  reply[opt_pos++] = DHCP_OPT_ROUTER;
  reply[opt_pos++] = 4;
  reply[opt_pos++] = AP_IP_BYTE0;
  reply[opt_pos++] = AP_IP_BYTE1;
  reply[opt_pos++] = AP_IP_BYTE2;
  reply[opt_pos++] = AP_IP_BYTE3;

  // Option 6: DNS Server (8.8.8.8 — pro forma, won't work without NAT)
  reply[opt_pos++] = DHCP_OPT_DNS;
  reply[opt_pos++] = 4;
  reply[opt_pos++] = 8;
  reply[opt_pos++] = 8;
  reply[opt_pos++] = 8;
  reply[opt_pos++] = 8;

  // Option 255: End
  reply[opt_pos++] = DHCP_OPT_END;

  // --- Send response as broadcast ---
  struct pbuf *reply_pbuf = pbuf_alloc(PBUF_TRANSPORT, opt_pos, PBUF_RAM);
  if (reply_pbuf) {
    memcpy(reply_pbuf->payload, reply, opt_pos);

    ip_addr_t broadcast;
    IP4_ADDR(ip_2_ip4(&broadcast), 255, 255, 255, 255);
    udp_sendto(pcb, reply_pbuf, &broadcast, DHCP_CLIENT_PORT);
    pbuf_free(reply_pbuf);

    printf("[DHCP] %s: assigned 192.168.4.%d\n",
           response_type == DHCP_OFFER ? "OFFER" : "ACK", g_dhcp_next_ip);
  }

  // Advance IP pool (rotating)
  if (response_type == DHCP_ACK) {
    g_dhcp_next_ip++;
    if (g_dhcp_next_ip > AP_POOL_END)
      g_dhcp_next_ip = AP_POOL_START;
  }
}

/**
 * @brief Starts minimal DHCP server for AP mode.
 */
static void dhcp_server_start() {
  if (g_dhcp_pcb)
    return; // Already running

  g_dhcp_pcb = udp_new();
  if (!g_dhcp_pcb) {
    printf("[DHCP] ERROR: Cannot create UDP PCB!\n");
    return;
  }

  // Bind to port 67 (DHCP server)
  err_t err = udp_bind(g_dhcp_pcb, IP_ANY_TYPE, DHCP_SERVER_PORT);
  if (err != ERR_OK) {
    printf("[DHCP] ERROR: Cannot bind port 67 (err=%d)\n", err);
    udp_remove(g_dhcp_pcb);
    g_dhcp_pcb = nullptr;
    return;
  }

  udp_recv(g_dhcp_pcb, dhcp_server_recv, nullptr);
  g_dhcp_next_ip = AP_POOL_START;
  printf("[DHCP] Server started. Pool: 192.168.4.%d — 192.168.4.%d\n",
         AP_POOL_START, AP_POOL_END);
}

/**
 * @brief Stops DHCP server.
 */
static void dhcp_server_stop() {
  if (g_dhcp_pcb) {
    udp_remove(g_dhcp_pcb);
    g_dhcp_pcb = nullptr;
    printf("[DHCP] Server stopped\n");
  }
}

// ============================================================================
// --- mDNS + POWER SAVE ---
// ============================================================================

/** mDNS hostname — the display is reachable as http://splitflap.local */
#define MDNS_HOSTNAME "splitflap"

static bool g_mdns_started = false;

/**
 * @brief Starts the mDNS responder (idempotent).
 *
 * Announces the hostname and the HTTP service so browsers and discovery
 * tools find the display as splitflap.local without knowing its IP.
 */
static void start_mdns() {
    if (g_mdns_started) return;

    cyw43_arch_lwip_begin();
    mdns_resp_init();
    if (mdns_resp_add_netif(netif_default, MDNS_HOSTNAME) == ERR_OK) {
        mdns_resp_add_service(netif_default, MDNS_HOSTNAME, "_http",
                              DNSSD_PROTO_TCP, 80, nullptr, nullptr);
        g_mdns_started = true;
        printf("[WIFI] mDNS up — http://%s.local\n", MDNS_HOSTNAME);
    }
    cyw43_arch_lwip_end();
}

void wifi_manager_apply_power_save() {
    // 0 = off (lowest latency), 1 = balanced, 2 = aggressive (lowest power).
    // Applied on connect and whenever the config changes.
    switch (config_manager_get()->wifi_power_save) {
        case 1:  cyw43_wifi_pm(&cyw43_state, CYW43_PERFORMANCE_PM); break;
        case 2:  cyw43_wifi_pm(&cyw43_state, CYW43_AGGRESSIVE_PM);  break;
        default: cyw43_wifi_pm(&cyw43_state, CYW43_NONE_PM);        break;
    }
}

// ============================================================================
// --- WIFI MANAGER — IMPLEMENTATION ---
// ============================================================================

bool wifi_manager_init() {
  printf("[WIFI] Initializing CYW43 WiFi chip...\n");

  // Initialize CYW43 architecture
  if (cyw43_arch_init()) {
    printf("[WIFI] ERROR: Cannot initialize CYW43!\n");
    g_wifi_state = WIFI_STATE_ERROR;
    return false;
  }

  SystemConfig *cfg = config_manager_get();

  if (cfg->wifi.ap_mode || cfg->wifi.ssid[0] == '\0') {
    // AP mode — either explicitly forced, or no SSID set (clean system)
    printf("[WIFI] No SSID set. Switching to AP mode.\n");
    wifi_manager_start_ap();
  } else {
    // STA mode — connecting to existing network with retries
    cyw43_arch_enable_sta_mode();
    g_wifi_state = WIFI_STATE_CONNECTING;

    int result;
    for (int attempt = 1; attempt <= WIFI_MAX_ATTEMPTS; attempt++) {
      printf("[WIFI] Connecting to \"%s\" (attempt %d/%d)...\n", cfg->wifi.ssid,
             attempt, WIFI_MAX_ATTEMPTS);

      result = cyw43_arch_wifi_connect_timeout_ms(
          cfg->wifi.ssid, cfg->wifi.password, CYW43_AUTH_WPA2_AES_PSK,
          WIFI_CONNECT_TIMEOUT_MS);

      if (result == 0) {
        // Successful connection
        cyw43_arch_lwip_begin();
        const char *ip = ip4addr_ntoa(netif_ip4_addr(netif_list));
        strncpy(g_ip_address, ip, sizeof(g_ip_address) - 1);
        g_wifi_state = WIFI_STATE_CONNECTED;
        g_reconnect_attempts = 0;
        printf("[WIFI] Connected! IP: %s\n", g_ip_address);
        cyw43_arch_lwip_end();
        start_mdns();
        wifi_manager_apply_power_save();
        break;
      }

      printf("[WIFI] Attempt %d failed (code %d).%s\n", attempt, result,
             (attempt < WIFI_MAX_ATTEMPTS) ? " Retrying in 2s..." : "");
    }

    if (g_wifi_state != WIFI_STATE_CONNECTED) {
      printf("[WIFI] All %d attempts failed. Switching to AP mode.\n",
             WIFI_MAX_ATTEMPTS);
      wifi_manager_start_ap();
    }
  }

  g_last_check_ms = to_ms_since_boot(get_absolute_time());
  return (g_wifi_state != WIFI_STATE_ERROR);
}

void wifi_manager_update() {
  uint32_t now_ms = to_ms_since_boot(get_absolute_time());

  // Check state only periodically
  if ((now_ms - g_last_check_ms) < WIFI_CHECK_INTERVAL_MS)
    return;
  g_last_check_ms = now_ms;

  if (g_wifi_state == WIFI_STATE_CONNECTED) {
    // Check if we are still connected
    int link_status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    if (link_status != CYW43_LINK_UP) {
      printf("[WIFI] Connection lost! Attempting to reconnect...\n");
      g_wifi_state = WIFI_STATE_DISCONNECTED;
      g_reconnect_attempts = 0;
    }
  }

  // Reconnect asynchronously — a blocking connect here would freeze the
  // main loop (and every stepper motor) for up to 10 seconds per attempt.
  if (g_wifi_state == WIFI_STATE_DISCONNECTED) {
    if (g_reconnect_attempts >= WIFI_MAX_ATTEMPTS) {
      printf("[WIFI] %d failed reconnect attempts. Switching to AP mode.\n",
             WIFI_MAX_ATTEMPTS);
      wifi_manager_start_ap();
      return;
    }

    SystemConfig *cfg = config_manager_get();
    printf("[WIFI] Reconnect attempt %d/%d...\n", g_reconnect_attempts + 1,
           WIFI_MAX_ATTEMPTS);
    g_reconnect_attempts++;

    if (cyw43_arch_wifi_connect_async(cfg->wifi.ssid, cfg->wifi.password,
                                      CYW43_AUTH_WPA2_AES_PSK) == 0) {
      g_wifi_state = WIFI_STATE_CONNECTING;
      g_connect_start_ms = now_ms;
    }
    // On error stay DISCONNECTED — the attempt counts and we retry next tick

  } else if (g_wifi_state == WIFI_STATE_CONNECTING) {
    // Poll the async connect started above
    int link_status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);

    if (link_status == CYW43_LINK_UP) {
      cyw43_arch_lwip_begin();
      const char *ip = ip4addr_ntoa(netif_ip4_addr(netif_list));
      strncpy(g_ip_address, ip, sizeof(g_ip_address) - 1);
      cyw43_arch_lwip_end();
      g_wifi_state = WIFI_STATE_CONNECTED;
      g_reconnect_attempts = 0;
      printf("[WIFI] Reconnect successful! IP: %s\n", g_ip_address);
      start_mdns();
      wifi_manager_apply_power_save();
    } else if (link_status < 0 ||
               (now_ms - g_connect_start_ms) >= WIFI_CONNECT_TIMEOUT_MS) {
      // Negative status = failure (bad auth, no network); otherwise timeout
      printf("[WIFI] Reconnect attempt failed (status=%d)\n", link_status);
      g_wifi_state = WIFI_STATE_DISCONNECTED;
    }
  }
}

WiFiState wifi_manager_get_state() { return g_wifi_state; }

const char *wifi_manager_get_ip() { return g_ip_address; }

bool wifi_manager_is_network_available() {
  return (g_wifi_state == WIFI_STATE_CONNECTED ||
          g_wifi_state == WIFI_STATE_AP_ACTIVE);
}

void wifi_manager_start_ap() {
  SystemConfig *cfg = config_manager_get();
  printf("[WIFI] Starting AP mode: \"%s\"\n", cfg->wifi.ap_ssid);

  // 1. Enable AP mode on CYW43
  cyw43_arch_enable_ap_mode(
      cfg->wifi.ap_ssid,
      cfg->wifi.ap_password[0] ? cfg->wifi.ap_password : NULL,
      cfg->wifi.ap_password[0] ? CYW43_AUTH_WPA2_AES_PSK : CYW43_AUTH_OPEN);

  // Lock lwIP core while configuring netif and starting DHCP
  cyw43_arch_lwip_begin();

  // 2. Set static IP address on AP interface
  //    Without this step, AP interface has no IP!
  struct netif *ap_netif = &cyw43_state.netif[CYW43_ITF_AP];

  ip4_addr_t ip, mask, gw;
  IP4_ADDR(&ip, AP_IP_BYTE0, AP_IP_BYTE1, AP_IP_BYTE2, AP_IP_BYTE3);
  IP4_ADDR(&mask, 255, 255, 255, 0);
  IP4_ADDR(&gw, AP_IP_BYTE0, AP_IP_BYTE1, AP_IP_BYTE2, AP_IP_BYTE3);

  netif_set_addr(ap_netif, &ip, &mask, &gw);
  netif_set_up(ap_netif);

  printf("[WIFI] AP interface configured: IP=%d.%d.%d.%d\n", AP_IP_BYTE0,
         AP_IP_BYTE1, AP_IP_BYTE2, AP_IP_BYTE3);

  // 3. Start DHCP server — clients need to get IP
  dhcp_server_start();

  cyw43_arch_lwip_end();

  // 4. Save IP and state
  snprintf(g_ip_address, sizeof(g_ip_address), "%d.%d.%d.%d", AP_IP_BYTE0,
           AP_IP_BYTE1, AP_IP_BYTE2, AP_IP_BYTE3);
  g_wifi_state = WIFI_STATE_AP_ACTIVE;

  printf("[WIFI] AP active on %s\n", g_ip_address);
  printf("[WIFI] Connect to WiFi \"%s\" and open http://%s\n",
         cfg->wifi.ap_ssid, g_ip_address);
}

void wifi_manager_reconnect() {
  if (g_wifi_state == WIFI_STATE_AP_ACTIVE) {
    // Stop DHCP server and switch to STA
    cyw43_arch_lwip_begin();
    dhcp_server_stop();
    cyw43_arch_lwip_end();
    cyw43_arch_enable_sta_mode();
  }
  g_wifi_state = WIFI_STATE_DISCONNECTED;
  g_reconnect_attempts = 0;
}
