/**
 * @file lwipopts.h
 * @brief Konfigurace lwIP síťového stacku pro Split-Flap displej.
 *
 * Tento soubor definuje parametry lwIP stacku specifické pro
 * Raspberry Pi Pico 2 W. Nastavení je optimalizováno pro:
 * - HTTP server (Web UI, REST API)
 * - UDP server (příjem příkazů)
 * - MQTT klient (IoT integrace)
 * - NTP klient (synchronizace času)
 * - DNS resolver (pro MQTT a NTP)
 *
 * @note lwIP běží v "NO_SYS" režimu (bez operačního systému).
 *       Veškeré síťové operace jsou callback-based a non-blocking.
 *
 * @warning Zvětšení bufferů (MEM_SIZE, PBUF_POOL_SIZE) přímo
 *          ovlivňuje spotřebu RAM. Pico 2 W má 520 KB SRAM.
 */

#ifndef _LWIPOPTS_H
#define _LWIPOPTS_H

// Podpora pro C++
#ifdef __cplusplus
extern "C" {
#endif

// ============================================================================
// --- ZÁKLADNÍ NASTAVENÍ (bez externího OS) ---
// ============================================================================

/** Bare-metal mode — no operating system */
#define NO_SYS                      1

#define LWIP_SOCKET                 0
#define LWIP_NETCONN                0

/** Optimalizace: jeden pbuf na odchozí paket */
#define LWIP_NETIF_TX_SINGLE_PBUF   1

// ============================================================================
// --- POVOLENÉ PROTOKOLY ---
// ============================================================================

/** IPv4 — základní síťový protokol */
#define LWIP_IPV4                   1

/** TCP — pro HTTP server */
#define LWIP_TCP                    1

/** ICMP — pro ping (diagnostika) */
#define LWIP_ICMP                   1

/** UDP — pro NTP klient a UDP server */
#define LWIP_UDP                    1

/** DHCP — automatické získání IP adresy */
#define LWIP_DHCP                   1

/** ARP — překlad IP na MAC adresu */
#define LWIP_ARP                    1

/** Ethernet — pro WiFi rozhraní */
#define LWIP_ETHERNET               1

/** DNS — pro MQTT broker a NTP server resolve */
#define LWIP_DNS                    1

/** Počet DNS serverů (1 = od DHCP, 1 = záložní) */
#define DNS_MAX_SERVERS             2

// ============================================================================
// --- mDNS (splitflap.local) ---
// ============================================================================

/** mDNS responder — zařízení je dostupné jako http://splitflap.local */
#define LWIP_MDNS_RESPONDER         1

/** IGMP je nutné pro multicast (mDNS běží na 224.0.0.251) */
#define LWIP_IGMP                   1

/** mDNS vyžaduje rozšířený netif status callback */
#define LWIP_NETIF_EXT_STATUS_CALLBACK 1

/** Jedna ohlašovaná služba (_http) */
#define MDNS_MAX_SERVICES           1

/**
 * Pool sys_timeout záznamů. Výchozí vzorec LWIP_NUM_SYS_TIMEOUT_INTERNAL
 * NEZAPOČÍTÁVÁ mDNS responder — ten si při probe/announce a odložených
 * odpovědích alokuje několik timeoutů dynamicky. Bez rezervy se pool
 * vyčerpá a první další alokace (např. DNS timer NTP klienta) spadne na
 * "sys_timeout: timeout != NULL, pool MEMP_SYS_TIMEOUT is empty".
 * Jeden záznam má ~16 B, rezerva je levná.
 */
#define MEMP_NUM_SYS_TIMEOUT        (LWIP_NUM_SYS_TIMEOUT_INTERNAL + 8)

// ============================================================================
// --- MQTT PODPORA ---
// ============================================================================

/** Povolit vestavěný MQTT klient (lwip/apps/mqtt) */
#define LWIP_MQTT                   1

/** Maximální velikost MQTT zprávy (HA discovery payload je ~400 B) */
#define MQTT_OUTPUT_RINGBUF_SIZE    1024

/** Maximální velikost přijaté MQTT zprávy */
#define MQTT_VAR_HEADER_BUFFER_LEN  128

// ============================================================================
// --- PAMĚŤOVÉ NASTAVENÍ ---
// ============================================================================

/** Zarovnání paměti na 4 bajty (ARM architektura) */
#define MEM_ALIGNMENT               4

/** Velikost heap paměti pro lwIP [bajty] */
#define MEM_SIZE                    8000

/** Maximální počet TCP segmentů v odchozí frontě */
#define MEMP_NUM_TCP_SEG            32

/** Maximální počet ARP záznamů ve frontě */
#define MEMP_NUM_ARP_QUEUE          10

/** Počet pbuf bufferů v pool (pro příjem dat) */
#define PBUF_POOL_SIZE              24

/** Maximální počet ARP tabulkových záznamů */
#define LWIP_ARP_NUM_ENTRIES        10

/** Počet klientských dat na síťové rozhraní (+1 pro mDNS responder) */
#define LWIP_NUM_NETIF_CLIENT_DATA  2

// ============================================================================
// --- TCP PARAMETRY ---
// ============================================================================

/** Maximum Segment Size — standardní Ethernet MTU */
#define TCP_MSS                     1460

/** TCP okno příjmu (velikost bufferu pro příchozí data) */
#define TCP_WND                     (8 * TCP_MSS)

/** TCP odesílací buffer */
#define TCP_SND_BUF                 (8 * TCP_MSS)

/** TCP odesílací fronta (počet segmentů) */
#define TCP_SND_QUEUELEN            ((4 * (TCP_SND_BUF) + (TCP_MSS - 1)) / (TCP_MSS))

/** Maximální počet současných TCP spojení */
#define MEMP_NUM_TCP_PCB            8

/** Maximální počet naslouchajících TCP socketů */
#define MEMP_NUM_TCP_PCB_LISTEN     4

// ============================================================================
// --- UDP PARAMETRY ---
// ============================================================================

/** Maximální počet současných UDP socketů (+2 pro mDNS/IGMP) */
#define MEMP_NUM_UDP_PCB            8

#ifdef __cplusplus
}
#endif

#endif // _LWIPOPTS_H