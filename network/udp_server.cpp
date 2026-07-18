/**
 * @file udp_server.cpp
 * @brief Implementation of UDP server for receiving show commands.
 *
 * Uses lwIP UDP API with receive callback. Each packet carries one JSON
 * command in the shared show grammar (see show_request.h); the JSON
 * response is sent back to the sender.
 */

#include "udp_server.h"
#include "../network/show_request.h"
#include "../ipc.h"
#include "pico/stdlib.h"
#include "lwip/udp.h"
#include <cstdio>
#include <cstring>

// ============================================================================
// --- INTERNAL STATE ---
// ============================================================================

/** UDP PCB */
static struct udp_pcb* g_udp_pcb = nullptr;
static bool g_udp_running = false;

// ============================================================================
// --- UDP RECEIVE CALLBACK ---
// ============================================================================

/**
 * @brief Callback called upon UDP packet reception.
 *
 * Parses the JSON command and replies with the JSON result.
 */
static void udp_recv_callback(void* arg, struct udp_pcb* pcb, struct pbuf* p,
                               const ip_addr_t* addr, u16_t port) {
    if (!p) return;

    // Copy data to local buffer — a multi-screen show JSON can be ~1 KB
    char cmd[1024];
    int len = (p->tot_len < (int)sizeof(cmd) - 1) ? p->tot_len : (int)sizeof(cmd) - 1;
    pbuf_copy_partial(p, cmd, len, 0);
    cmd[len] = '\0';
    pbuf_free(p);

    // Remove trailing whitespace
    while (len > 0 && (cmd[len-1] == '\n' || cmd[len-1] == '\r' || cmd[len-1] == ' ')) {
        cmd[--len] = '\0';
    }

    printf("[UDP] Received: \"%s\" from %s:%d\n", cmd, ipaddr_ntoa(addr), port);

    char response[384];
    show_request_handle_json(cmd, len, response, sizeof(response));

    // Reply to sender with the result
    int resp_len = strlen(response);
    struct pbuf* resp_pbuf = pbuf_alloc(PBUF_TRANSPORT, resp_len, PBUF_RAM);
    if (resp_pbuf) {
        memcpy(resp_pbuf->payload, response, resp_len);
        udp_sendto(pcb, resp_pbuf, addr, port);
        pbuf_free(resp_pbuf);
    }
}

// ============================================================================
// --- UDP SERVER API — IMPLEMENTATION ---
// ============================================================================

bool udp_server_start(uint16_t port) {
    g_udp_pcb = udp_new();
    if (!g_udp_pcb) {
        printf("[UDP] ERROR: Cannot create UDP PCB!\n");
        return false;
    }

    err_t err = udp_bind(g_udp_pcb, IP_ANY_TYPE, port);
    if (err != ERR_OK) {
        printf("[UDP] ERROR: Cannot bind to port %d\n", port);
        udp_remove(g_udp_pcb);
        g_udp_pcb = nullptr;
        return false;
    }

    udp_recv(g_udp_pcb, udp_recv_callback, nullptr);
    g_udp_running = true;

    printf("[UDP] Server running on port %d\n", port);
    return true;
}

void udp_server_stop() {
    if (g_udp_pcb) {
        udp_remove(g_udp_pcb);
        g_udp_pcb = nullptr;
    }
    g_udp_running = false;
    printf("[UDP] Server stopped\n");
}

bool udp_server_is_running() {
    return g_udp_running;
}
