/**
 * @file http_server.cpp
 * @brief Implementation of HTTP server with REST API and chunked TCP sending.
 *
 * ## Architecture
 *
 * lwIP TCP callback API (non-blocking):
 * - One listener PCB on a given port
 * - Each connection gets its own PCB + HttpConnection state
 * - Large responses (Web UI ~20 KB) are sent in chunks
 *
 * ## Chunked sending
 *
 * Problem: lwIP TCP send buffer (tcp_sndbuf) is limited (~11 KB).
 * Web UI HTML is ~20 KB → cannot be sent at once.
 *
 * Solution:
 * 1. In recv callback: process request, write as much as fits
 * 2. In sent callback: write next chunk after previous is acknowledged
 * 3. After sending all data: tcp_close()
 *
 * ## Connection lifecycle
 *
 * accept → recv (process request) → write chunk → sent → write chunk → ... → close
 *
 * Timeout: poll callback every 2 seconds, close after 10 s without activity.
 */

#include "http_server.h"
#include "../config/config_manager.h"
#include "../display/show_controller.h"
#include "../network/show_request.h"
#include "../animation/animation_controller.h"
#include "../digit/splitflap_digit.h"
#include "../network/wifi_manager.h"
#include "../network/ntp_client.h"
#include "../web/web_ui.h"
#include "../util/json_mini.h"
#include "../util/version.h"
#include "../ipc.h"
#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "hardware/watchdog.h"
#include "lwip/tcp.h"
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>

// ============================================================================
// --- CONSTANTS ---
// ============================================================================

/** Maximum size of HTTP request — a config POST with 8 full charsets
 *  (~240 bytes each) plus headers exceeds 2 KB */
#define HTTP_MAX_REQUEST    4096

/** Maximum number of concurrent connections */
#define HTTP_MAX_CONNECTIONS 4

/** Connection timeout [poll ticks] — poll is every 2 s, 5 ticks = 10 s */
#define HTTP_POLL_TIMEOUT   5

// ============================================================================
// --- PER-CONNECTION STATE ---
// ============================================================================

/**
 * @brief State of one HTTP connection.
 *
 * Keeps pointer to data to send and offset, how much was
 * written to TCP send buffer so far. Data can be:
 * - Static HTML from flash (Web UI)
 * - Dynamic JSON from API handler (stored in response_buf)
 */
/** Deferred action executed after the HTTP response has been sent */
enum AfterSendAction : uint8_t {
    AFTER_NONE   = 0,
    AFTER_REBOOT = 1,   ///< Normal reboot (config changes, restore, ...)
    AFTER_BOOTSEL = 2   ///< Reboot into the UF2 bootloader (firmware update)
};

struct HttpConnection {
    bool active;                    ///< Connection is active

    // Data to send (header + body)
    char header[256];               ///< HTTP header
    int header_len;                 ///< Header length
    bool header_written;            ///< Header already written to TCP

    const char* body;               ///< Response body (pointer — flash or response_buf)
    int body_len;                   ///< Body length
    int body_offset;                ///< How much of body already written to TCP

    // Buffer for dynamic responses (JSON, short HTML).
    // Must hold the full config JSON: 16 digits with 63-char charsets
    // serialize to ~5.5 KB worst case.
    char response_buf[8192];        ///< Buffer for API responses
    bool owns_body;                 ///< true if body points to response_buf

    // Timeout
    uint8_t poll_count;             ///< Number of poll ticks without activity

    // Action after sending
    uint8_t after_send;             ///< AfterSendAction once the response is out

    // Buffer for incoming request (TCP fragmentation handling)
    char request_buf[HTTP_MAX_REQUEST];
    int request_len;
};

/** Connection pool */
static HttpConnection g_connections[HTTP_MAX_CONNECTIONS];

/** Listener PCB */
static struct tcp_pcb* g_http_pcb = nullptr;

/** Flag if server is running */
static bool g_http_running = false;

// ============================================================================
// --- REFERENCE TO GLOBAL DIGITS ---
// ============================================================================

extern SplitFlapDigit g_all_digits[];
extern uint8_t g_num_active_digits;

// ============================================================================
// --- CONNECTION MANAGEMENT ---
// ============================================================================

/**
 * @brief Allocates new connection from pool.
 */
static HttpConnection* conn_alloc() {
    for (int i = 0; i < HTTP_MAX_CONNECTIONS; i++) {
        if (!g_connections[i].active) {
            memset(&g_connections[i], 0, sizeof(HttpConnection));
            g_connections[i].active = true;
            return &g_connections[i];
        }
    }
    return nullptr; // Pool is full
}

/**
 * @brief Frees connection back to pool.
 */
static void conn_free(HttpConnection* conn) {
    if (conn) conn->active = false;
}

/**
 * @brief Closes TCP connection and frees connection state.
 */
static void conn_close(struct tcp_pcb* tpcb, HttpConnection* conn) {
    tcp_arg(tpcb, nullptr);
    tcp_recv(tpcb, nullptr);
    tcp_sent(tpcb, nullptr);
    tcp_err(tpcb, nullptr);
    tcp_poll(tpcb, nullptr, 0);
    tcp_close(tpcb);
    conn_free(conn);
}

/**
 * @brief Executes the connection's deferred action once the response is out.
 *
 * The short sleep lets the last TCP packets leave the WiFi chip so the
 * browser actually receives the confirmation before the device vanishes.
 */
static void do_after_send(HttpConnection* conn) {
    switch (conn->after_send) {
        case AFTER_REBOOT:
            sleep_ms(200);
            watchdog_reboot(0, 0, 0);
            break;
        case AFTER_BOOTSEL:
            // Re-enumerates as the UF2 mass-storage bootloader. The config
            // sector (top of flash) is untouched by UF2 flashing, so all
            // settings survive the firmware update.
            sleep_ms(200);
            reset_usb_boot(0, 0);
            break;
        default:
            break;
    }
}

/**
 * @brief TCP error callback — connection was aborted (e.g. client RST).
 *
 * lwIP has already freed the PCB at this point; without this callback the
 * HttpConnection slot would stay marked active forever and the pool would
 * leak until the server stops accepting connections.
 */
static void http_err_callback(void* arg, err_t err) {
    HttpConnection* conn = (HttpConnection*)arg;
    if (conn) {
        printf("[HTTP] Connection aborted (err=%d)\n", (int)err);
        conn_free(conn);
    }
}

// ============================================================================
// --- CHUNKED TCP SENDING ---
// ============================================================================

/**
 * @brief Writes as much data as possible to TCP send buffer.
 *
 * First writes header (if not yet), then body in chunks.
 * Returns true if everything was written, false if it needs to wait for tcp_sent.
 *
 * @param tpcb  TCP PCB
 * @param conn  Connection state
 * @return      true if complete response was written
 */
static bool try_write_more(struct tcp_pcb* tpcb, HttpConnection* conn) {
    // --- Header ---
    if (!conn->header_written) {
        u16_t available = tcp_sndbuf(tpcb);
        if (available < (u16_t)conn->header_len) return false;

        err_t err = tcp_write(tpcb, conn->header, conn->header_len, TCP_WRITE_FLAG_COPY);
        if (err != ERR_OK) return false;
        conn->header_written = true;
    }

    // --- Body ---
    while (conn->body_offset < conn->body_len) {
        u16_t available = tcp_sndbuf(tpcb);
        if (available == 0) {
            tcp_output(tpcb);
            return false; // Wait for tcp_sent callback
        }

        int remaining = conn->body_len - conn->body_offset;
        int chunk = (remaining < (int)available) ? remaining : (int)available;

        // Limit chunk to reasonable size (prevent fragmentation)
        if (chunk > 2048) chunk = 2048;

        // For flash data we don't use TCP_WRITE_FLAG_COPY (RAM saving)
        // For response_buf data we must COPY (buffer might be overwritten)
        uint8_t flags = conn->owns_body ? TCP_WRITE_FLAG_COPY : 0;

        err_t err = tcp_write(tpcb, conn->body + conn->body_offset, chunk, flags);
        if (err != ERR_OK) {
            tcp_output(tpcb);
            return false; // Buffer full, wait
        }

        conn->body_offset += chunk;
    }

    tcp_output(tpcb);
    return true; // All written
}

// ============================================================================
// --- TCP CALLBACKS ---
// ============================================================================

/**
 * @brief Callback called after sending data is acknowledged (ACK).
 *
 * Attempts to write next chunk. After sending all data,
 * closes connection.
 */
static err_t http_sent_callback(void* arg, struct tcp_pcb* tpcb, u16_t len) {
    HttpConnection* conn = (HttpConnection*)arg;
    if (!conn) { tcp_close(tpcb); return ERR_OK; }

    conn->poll_count = 0; // Reset timeout

    if (try_write_more(tpcb, conn)) {
        // All sent
        do_after_send(conn);
        conn_close(tpcb, conn);
    }

    return ERR_OK;
}

/**
 * @brief Poll callback — timeout protection.
 *
 * Called every 2 seconds. If connection has no activity
 * for HTTP_POLL_TIMEOUT ticks, close it.
 */
static err_t http_poll_callback(void* arg, struct tcp_pcb* tpcb) {
    HttpConnection* conn = (HttpConnection*)arg;
    if (!conn) { tcp_close(tpcb); return ERR_OK; }

    conn->poll_count++;
    if (conn->poll_count >= HTTP_POLL_TIMEOUT) {
        printf("[HTTP] Timeout — closing connection\n");
        conn_close(tpcb, conn);
    }

    return ERR_OK;
}

// ============================================================================
// --- HTTP RESPONSE HELPERS ---
// ============================================================================

/**
 * @brief Prepares HTTP response for sending.
 *
 * Builds header and sets body. Starts chunked sending.
 *
 * @param tpcb         TCP PCB
 * @param conn         Connection state
 * @param status       HTTP status code
 * @param content_type MIME type
 * @param body         Response body
 * @param body_len     Body length
 * @param body_is_copy true if body points to conn->response_buf
 */
static void prepare_response(struct tcp_pcb* tpcb, HttpConnection* conn,
                              int status, const char* content_type,
                              const char* body, int body_len, bool body_is_copy) {
    const char* status_text = (status == 200) ? "OK" :
                               (status == 404) ? "Not Found" :
                               (status == 400) ? "Bad Request" :
                               (status == 401) ? "Unauthorized" : "Internal Server Error";
    conn->header_len = snprintf(conn->header, sizeof(conn->header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n"
        "\r\n",
        status, status_text, content_type, body_len);

    conn->header_written = false;
    conn->body = body;
    conn->body_len = body_len;
    conn->body_offset = 0;
    conn->owns_body = body_is_copy;

    // Start sending
    if (try_write_more(tpcb, conn)) {
        // Small response — all sent at once
        do_after_send(conn);
        conn_close(tpcb, conn);
    }
    // Otherwise wait for tcp_sent callback for next chunks
}

/**
 * @brief Sends JSON response.
 */
static void send_json(struct tcp_pcb* tpcb, HttpConnection* conn,
                       int status, const char* json) {
    int json_len = strlen(json);
    // Copy JSON to connection buffer
    int copy_len = (json_len < (int)sizeof(conn->response_buf) - 1)
                   ? json_len : (int)sizeof(conn->response_buf) - 1;
    memcpy(conn->response_buf, json, copy_len);
    conn->response_buf[copy_len] = '\0';

    prepare_response(tpcb, conn, status, "application/json",
                     conn->response_buf, copy_len, true);
}

/**
 * @brief Sends HTML response from flash memory (zero-copy for large pages).
 */
static void send_html_flash(struct tcp_pcb* tpcb, HttpConnection* conn,
                             int status, const char* html, int html_len) {
    prepare_response(tpcb, conn, status, "text/html; charset=utf-8",
                     html, html_len, false);
}

// ============================================================================
// --- HTTP REQUEST PARSING ---
// ============================================================================

static const char* find_body(const char* request) {
    const char* body = strstr(request, "\r\n\r\n");
    return body ? body + 4 : nullptr;
}

// ============================================================================
// --- API HANDLERS ---
// ============================================================================

/**
 * @brief snprintf-style append that clamps the position to the buffer.
 *
 * A plain `pos += snprintf(...)` pattern lets a truncated write push pos
 * past the buffer size — the next call's size argument then goes negative
 * and, converted to size_t, unbounded. This helper caps pos at cap - 1.
 *
 * @return New position in the buffer (≤ cap - 1)
 */
static int json_cat(char* buf, int pos, int cap, const char* fmt, ...)
    __attribute__((format(printf, 4, 5)));

static int json_cat(char* buf, int pos, int cap, const char* fmt, ...) {
    if (pos < 0 || pos >= cap) return cap - 1;
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(buf + pos, cap - pos, fmt, args);
    va_end(args);
    if (written > 0) pos += written;
    if (pos > cap - 1) pos = cap - 1;
    return pos;
}

/**
 * @brief Appends a JSON-escaped string (UTF-8 passes through).
 *
 * @return New position in the buffer
 */
static int json_append_escaped(char* json, int pos, int buf_size, const char* str) {
    if (pos < 0 || pos > buf_size - 1) return buf_size - 1;
    for (int i = 0; str[i] && pos < buf_size - 3; i++) {
        unsigned char c = (unsigned char)str[i];
        if (c == '"' || c == '\\') json[pos++] = '\\';
        if (c >= 0x20) json[pos++] = (char)c; // skip control chars, keep UTF-8
    }
    json[pos] = '\0';
    return pos;
}

static void handle_api_status(struct tcp_pcb* tpcb, HttpConnection* conn) {
    // 16 digits × ~120 bytes (incl. motor-guard stats) + 8 shows × ~80 bytes
    char json[4096];
    int pos = 0;
    int16_t score_l, score_r;
    show_controller_get_score(&score_l, &score_r);

    pos = json_cat(json, pos, sizeof(json),
        "{\"fw\":\"%s\",\"build\":\"%s\",\"reset\":\"%s\","
        "\"wifi_state\":%d,\"ip\":\"%s\",\"ntp_synced\":%s,"
        "\"score\":[%d,%d],\"active_screen\":%d,\"current_text\":\"",
        FW_VERSION, FW_BUILD_DATE, g_reset_reason,
        (int)wifi_manager_get_state(),
        wifi_manager_get_ip(),
        ntp_is_synced() ? "true" : "false",
        score_l, score_r,
        (int)show_controller_active_screen());

    pos = json_append_escaped(json, pos, sizeof(json), show_controller_get_current_text());

    // Show stack, bottom → top (last entry = active show)
    pos = json_cat(json, pos, sizeof(json), "\",\"shows\":[");
    uint8_t stack_size = show_controller_stack_size();
    for (uint8_t i = 0; i < stack_size && pos < (int)sizeof(json) - 128; i++) {
        const Show* s = show_controller_stack_at(i);
        if (!s) break;
        pos = json_cat(json, pos, sizeof(json), "%s{\"name\":\"", i > 0 ? "," : "");
        pos = json_append_escaped(json, pos, sizeof(json), s->name);
        pos = json_cat(json, pos, sizeof(json),
            "\",\"lifetime\":%d,\"duration\":%u,\"rotations\":%d,\"screens\":%d}",
            (int)s->lifetime, (unsigned)s->duration_s, s->rotations, s->num_screens);
    }

    pos = json_cat(json, pos, sizeof(json),
        "],\"num_digits\":%d,\"digits\":[", g_num_active_digits);

    for (int i = 0; i < g_num_active_digits && pos < (int)sizeof(json) - 192; i++) {
        pos = json_cat(json, pos, sizeof(json), "%s{\"char\":\"", i > 0 ? "," : "");
        pos = json_append_escaped(json, pos, sizeof(json), g_all_digits[i].current_char);
        pos = json_cat(json, pos, sizeof(json), "\",\"target\":\"");
        pos = json_append_escaped(json, pos, sizeof(json), g_all_digits[i].target_char);
        // Motor guard diagnostics: total run time, heat bucket fill,
        // cooldown flag, and accumulated hall-sync corrections (slip)
        const MotorGuardConfig* guard = &config_manager_get()->motor_guard;
        int heat_pct = 0;
        if (guard->max_run_s > 0) {
            heat_pct = (int)(g_all_digits[i].heat_ms /
                             ((float)guard->max_run_s * 10.0f)); // ms → %
            if (heat_pct > 100) heat_pct = 100;
        }
        pos = json_cat(json, pos, sizeof(json),
            "\",\"state\":%d,\"flap\":%d,\"run_s\":%u,\"heat\":%d,"
            "\"cooling\":%s,\"slip\":%u}",
            (int)g_all_digits[i].state,
            g_all_digits[i].current_flap_index,
            (unsigned)(g_all_digits[i].total_run_ms / 1000u),
            heat_pct,
            g_all_digits[i].cooling ? "true" : "false",
            (unsigned)g_all_digits[i].stepper.slip_steps_accum);
    }

    pos = json_cat(json, pos, sizeof(json), "]}");
    send_json(tpcb, conn, 200, json);
}

static void handle_api_config_get(struct tcp_pcb* tpcb, HttpConnection* conn) {
    int len = config_manager_to_json(conn->response_buf, sizeof(conn->response_buf));
    prepare_response(tpcb, conn, 200, "application/json",
                     conn->response_buf, len, true);
}

static void handle_api_config_post(struct tcp_pcb* tpcb, HttpConnection* conn, const char* body) {
    if (!body || strlen(body) == 0) {
        send_json(tpcb, conn, 400, "{\"error\":\"empty body\"}");
        return;
    }

    if (config_manager_from_json(body, strlen(body))) {
        // Flash save stays synchronous so a reboot right after the response
        // (e.g. /api/reset flow) can never race it. It runs with IRQs
        // disabled and is self-contained.
        config_manager_save();
        // Applying the config touches steppers, SPI, and lwIP servers —
        // that state is owned by the main loop, so defer (we are in
        // lwIP IRQ context here).
        ipc_request_action(ACTION_APPLY_MOTION | ACTION_APPLY_SPI |
                           ACTION_APPLY_DISPLAY | ACTION_PROTO_RELOAD);
        send_json(tpcb, conn, 200, "{\"status\":\"ok\",\"message\":\"Config saved\"}");
    } else {
        send_json(tpcb, conn, 400, "{\"error\":\"invalid JSON\"}");
    }
}

static void handle_api_text(struct tcp_pcb* tpcb, HttpConnection* conn, const char* body) {
    char text[MAX_TEXT_LEN] = "";
    if (body) {
        json_find_string(body, strlen(body), "text", text, sizeof(text));
        if (text[0] == '\0' && strncmp(body, "text=", 5) == 0) {
            strncpy(text, body + 5, sizeof(text) - 1);
        }
    }

    int len = strlen(text);
    while (len > 0 && (text[len-1] == '\n' || text[len-1] == '\r' || text[len-1] == ' ')) {
        text[--len] = '\0';
    }

    if (len > 0) {
        // Permanent single-screen show named "text" (replaces the previous one)
        show_request_quick_text(text);
        send_json(tpcb, conn, 200, "{\"status\":\"ok\"}");
    } else {
        send_json(tpcb, conn, 400, "{\"error\":\"empty text\"}");
    }
}

/**
 * @brief GET /api/shows — full dump of the show stack including screens.
 *
 * Unlike /api/status (polled every 500 ms) this returns everything the
 * editor needs. Nested JSON is fine here — it is output only, the
 * lightweight parser is only a constraint for input.
 */
static void handle_api_shows(struct tcp_pcb* tpcb, HttpConnection* conn) {
    // Built directly in the connection's response buffer — a full stack
    // (8 shows × 6 screens) exceeds a comfortable IRQ stack allocation
    char* json = conn->response_buf;
    const int cap = (int)sizeof(conn->response_buf);
    int pos = 0;

    pos = json_cat(json, pos, cap, "{\"active_screen\":%d,\"shows\":[",
                   (int)show_controller_active_screen());

    uint8_t stack_size = show_controller_stack_size();
    for (uint8_t i = 0; i < stack_size && pos < cap - 256; i++) {
        const Show* s = show_controller_stack_at(i);
        if (!s) break;
        pos = json_cat(json, pos, cap, "%s{\"name\":\"", i > 0 ? "," : "");
        pos = json_append_escaped(json, pos, cap, s->name);
        pos = json_cat(json, pos, cap,
            "\",\"lifetime\":%d,\"duration\":%u,\"rotations\":%d,\"screens\":[",
            (int)s->lifetime, (unsigned)s->duration_s, s->rotations);
        for (int j = 0; j < s->num_screens && pos < cap - 256; j++) {
            const ShowScreen* sc = &s->screens[j];
            pos = json_cat(json, pos, cap,
                "%s{\"type\":%d,\"dur\":%d,\"anim\":%d,\"cdend\":%d,\"target\":%u,\"text\":\"",
                j > 0 ? "," : "", (int)sc->type, sc->duration_s, sc->anim_mode,
                sc->countdown_end, (unsigned)sc->target_epoch);
            pos = json_append_escaped(json, pos, cap, sc->text);
            pos = json_cat(json, pos, cap, "\"}");
        }
        pos = json_cat(json, pos, cap, "]}");
    }
    pos = json_cat(json, pos, cap, "]}");

    prepare_response(tpcb, conn, 200, "application/json", json, pos, true);
}

static void handle_api_show(struct tcp_pcb* tpcb, HttpConnection* conn, const char* body) {
    if (!body) {
        send_json(tpcb, conn, 400, "{\"error\":\"missing body\"}");
        return;
    }

    ShowMessage msg;
    msg.cmd = CMD_PUSH_SHOW;
    msg.move_dir = 0;
    msg.in_place = false;
    json_find_bool(body, strlen(body), "in_place", &msg.in_place);
    char err[48];
    if (!show_request_parse_show(body, strlen(body), &msg.show, err, sizeof(err))) {
        char resp[80];
        snprintf(resp, sizeof(resp), "{\"error\":\"%s\"}", err);
        send_json(tpcb, conn, 400, resp);
        return;
    }

    ipc_post_show_message(&msg);
    char resp[64];
    snprintf(resp, sizeof(resp), "{\"status\":\"ok\",\"show\":\"%s\"}", msg.show.name);
    send_json(tpcb, conn, 200, resp);
}

static void handle_api_show_delete(struct tcp_pcb* tpcb, HttpConnection* conn, const char* body) {
    ShowMessage msg;
    msg.cmd = CMD_DELETE_SHOW;
    msg.in_place = false;
    msg.move_dir = 0;
    if (!body || !json_find_string(body, strlen(body), "name", msg.name, sizeof(msg.name))
        || msg.name[0] == '\0') {
        send_json(tpcb, conn, 400, "{\"error\":\"missing show name\"}");
        return;
    }
    ipc_post_show_message(&msg);
    send_json(tpcb, conn, 200, "{\"status\":\"ok\"}");
}

static void handle_api_show_move(struct tcp_pcb* tpcb, HttpConnection* conn, const char* body) {
    ShowMessage msg;
    msg.cmd = CMD_MOVE_SHOW;
    msg.in_place = false;
    int dir = 0;
    if (!body || !json_find_string(body, strlen(body), "name", msg.name, sizeof(msg.name))
        || msg.name[0] == '\0' || !json_find_int(body, strlen(body), "dir", &dir)
        || dir == 0) {
        send_json(tpcb, conn, 400, "{\"error\":\"move needs name and dir\"}");
        return;
    }
    msg.move_dir = (dir > 0) ? 1 : -1;
    ipc_post_show_message(&msg);
    send_json(tpcb, conn, 200, "{\"status\":\"ok\"}");
}

static void handle_api_score(struct tcp_pcb* tpcb, HttpConnection* conn, const char* body) {
    if (!body) {
        send_json(tpcb, conn, 400, "{\"error\":\"missing body\"}");
        return;
    }
    int len = strlen(body);
    int l, r, dl, dr;
    if (json_find_int(body, len, "dl", &dl) | json_find_int(body, len, "dr", &dr)) {
        if (!json_find_int(body, len, "dl", &dl)) dl = 0;
        if (!json_find_int(body, len, "dr", &dr)) dr = 0;
        ipc_request_score((int16_t)dl, (int16_t)dr, true);
    } else if (json_find_int(body, len, "left", &l) | json_find_int(body, len, "right", &r)) {
        if (!json_find_int(body, len, "left", &l)) l = 0;
        if (!json_find_int(body, len, "right", &r)) r = 0;
        ipc_request_score((int16_t)l, (int16_t)r, false);
    } else {
        send_json(tpcb, conn, 400, "{\"error\":\"score needs left/right or dl/dr\"}");
        return;
    }
    send_json(tpcb, conn, 200, "{\"status\":\"ok\"}");
}

static void handle_api_calibrate(struct tcp_pcb* tpcb, HttpConnection* conn) {
    // Digit state machines are owned by the main loop — request, don't touch
    ipc_request_action(ACTION_CALIBRATE);
    send_json(tpcb, conn, 200, "{\"status\":\"ok\",\"message\":\"Calibration started\"}");
}

static void handle_api_clear(struct tcp_pcb* tpcb, HttpConnection* conn) {
    // Blanks the display and empties the whole show stack
    ShowMessage msg;
    msg.cmd = CMD_CLEAR;
    msg.in_place = false;
    msg.move_dir = 0;
    ipc_post_show_message(&msg);
    send_json(tpcb, conn, 200, "{\"status\":\"ok\"}");
}

static void handle_api_step(struct tcp_pcb* tpcb, HttpConnection* conn, const char* body) {
    int digit = -1;
    if (body) {
        const char* pos = strstr(body, "\"digit\"");
        if (pos) {
            pos += 7; // Skip '"digit"'
            while (*pos && (*pos == ' ' || *pos == ':' || *pos == '\t')) pos++;
            digit = atoi(pos);
        }
    }

    if (digit >= 0 && digit < g_num_active_digits) {
        // Executed by the main loop — digit state is not IRQ-safe
        ipc_request_digit_step((uint8_t)digit);
        send_json(tpcb, conn, 200, "{\"status\":\"ok\"}");
    } else {
        send_json(tpcb, conn, 400, "{\"error\":\"invalid digit\"}");
    }
}

// ============================================================================
// --- HTTP REQUEST ROUTER ---
// ============================================================================

static void send_cors_response(struct tcp_pcb* tpcb, HttpConnection* conn) {
    const char* resp = "HTTP/1.1 204 No Content\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
        "Access-Control-Allow-Headers: Content-Type\r\n"
        "Access-Control-Max-Age: 86400\r\n"
        "Content-Length: 0\r\n"
        "\r\n";
    int len = strlen(resp);
    memcpy(conn->response_buf, resp, len);
    conn->header_len = 0;
    conn->header_written = true;
    conn->body = conn->response_buf;
    conn->body_len = len;
    conn->body_offset = 0;
    conn->owns_body = true;
    if (try_write_more(tpcb, conn)) {
        conn_close(tpcb, conn);
    }
}

static void route_request(struct tcp_pcb* tpcb, HttpConnection* conn,
                           const char* request, int req_len) {
    bool is_get = (strncmp(request, "GET ", 4) == 0);
    bool is_post = (strncmp(request, "POST ", 5) == 0);
    bool is_options = (strncmp(request, "OPTIONS ", 8) == 0);

    // CORS preflight — reply immediately
    if (is_options) {
        send_cors_response(tpcb, conn);
        return;
    }

    const char* url_start = strchr(request, ' ');
    if (!url_start) {
        send_json(tpcb, conn, 400, "{\"error\":\"bad request\"}");
        return;
    }
    url_start++;

    char url[128];
    int i = 0;
    while (*url_start && *url_start != ' ' && *url_start != '\r' && i < (int)sizeof(url) - 1) {
        url[i++] = *url_start++;
    }
    url[i] = '\0';

    const char* body = find_body(request);

    printf("[HTTP] %s %s (body=%s)\n",
           is_get ? "GET" : "POST", url, body ? "yes" : "no");

    // --- Authentication (optional) ---
    // When a UI password is configured, every /api/* request must carry it
    // in an "X-Auth" header. The HTML page and manifest stay open — the UI
    // itself prompts for the password and attaches the header.
    const char* password = config_manager_get()->ui_password;
    if (password[0] != '\0' && strncmp(url, "/api/", 5) == 0) {
        bool ok = false;
        const char* hdr = strstr(request, "\r\nX-Auth: ");
        if (hdr) {
            hdr += 10; // strlen("\r\nX-Auth: ")
            size_t plen = strlen(password);
            ok = (strncmp(hdr, password, plen) == 0) &&
                 (hdr[plen] == '\r' || hdr[plen] == '\n');
        }
        if (!ok) {
            send_json(tpcb, conn, 401, "{\"error\":\"unauthorized\"}");
            return;
        }
    }

    // --- Routing ---
    if (is_get && strcmp(url, "/api/status") == 0) {
        handle_api_status(tpcb, conn);
    } else if (is_get && strcmp(url, "/api/config") == 0) {
        handle_api_config_get(tpcb, conn);
    } else if (is_post && strcmp(url, "/api/config") == 0) {
        handle_api_config_post(tpcb, conn, body);
    } else if (is_post && strcmp(url, "/api/text") == 0) {
        handle_api_text(tpcb, conn, body);
    } else if (is_get && strcmp(url, "/api/shows") == 0) {
        handle_api_shows(tpcb, conn);
    } else if (is_post && strcmp(url, "/api/show") == 0) {
        handle_api_show(tpcb, conn, body);
    } else if (is_post && strcmp(url, "/api/show/delete") == 0) {
        handle_api_show_delete(tpcb, conn, body);
    } else if (is_post && strcmp(url, "/api/show/move") == 0) {
        handle_api_show_move(tpcb, conn, body);
    } else if (is_post && strcmp(url, "/api/score") == 0) {
        handle_api_score(tpcb, conn, body);
    } else if (is_post && strcmp(url, "/api/calibrate") == 0) {
        handle_api_calibrate(tpcb, conn);
    } else if (is_post && strcmp(url, "/api/clear") == 0) {
        handle_api_clear(tpcb, conn);
    } else if (is_post && strcmp(url, "/api/step") == 0) {
        handle_api_step(tpcb, conn, body);
    } else if (is_post && strcmp(url, "/api/reboot") == 0) {
        conn->after_send = AFTER_REBOOT;
        send_json(tpcb, conn, 200, "{\"status\":\"ok\",\"message\":\"Rebooting...\"}");
    } else if (is_post && strcmp(url, "/api/bootsel") == 0) {
        // Firmware update: device re-enumerates as a UF2 drive; the user
        // drags the new main.uf2 onto it. Config survives (see do_after_send)
        conn->after_send = AFTER_BOOTSEL;
        send_json(tpcb, conn, 200,
                  "{\"status\":\"ok\",\"message\":\"Entering bootloader\"}");
    } else if (is_post && strcmp(url, "/api/reset") == 0) {
        config_manager_reset_defaults();
        conn->after_send = AFTER_REBOOT;
        send_json(tpcb, conn, 200, "{\"status\":\"ok\",\"message\":\"Factory reset done. Rebooting...\"}");
    } else if (is_get && strcmp(url, "/manifest.json") == 0) {
        // PWA manifest so the UI can be installed on a phone home screen
        static const char manifest[] =
            "{\"name\":\"Split-Flap Display\",\"short_name\":\"SplitFlap\","
            "\"start_url\":\"/\",\"display\":\"standalone\","
            "\"background_color\":\"#111827\",\"theme_color\":\"#2563eb\","
            "\"icons\":[{\"src\":\"data:image/svg+xml,"
            "%3Csvg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 100 100'%3E"
            "%3Crect width='100' height='100' rx='16' fill='%23111827'/%3E"
            "%3Ctext x='50' y='68' font-size='52' text-anchor='middle' fill='white'"
            " font-family='monospace'%3ES%3C/text%3E%3C/svg%3E\","
            "\"sizes\":\"any\",\"type\":\"image/svg+xml\"}]}";
        prepare_response(tpcb, conn, 200, "application/manifest+json",
                         manifest, sizeof(manifest) - 1, false);
    } else if (is_get && (strcmp(url, "/") == 0 || strncmp(url, "/?", 2) == 0)) {
        // Serve Web UI directly from flash (zero-copy)
        int html_len = 0;
        const char* html = web_ui_get_html_ptr(&html_len);
        send_html_flash(tpcb, conn, 200, html, html_len);
    } else {
        send_json(tpcb, conn, 404, "{\"error\":\"Not found\"}");
    }
}

// ============================================================================
// --- TCP CALLBACKS ---
// ============================================================================

/**
 * @brief TCP receive callback — called on data reception.
 */
static err_t http_recv_callback(void* arg, struct tcp_pcb* tpcb, struct pbuf* p, err_t err) {
    HttpConnection* conn = (HttpConnection*)arg;

    if (!p) {
        // Client closed connection
        if (conn) conn_close(tpcb, conn);
        else tcp_close(tpcb);
        return ERR_OK;
    }

    if (!conn) {
        pbuf_free(p);
        tcp_close(tpcb);
        return ERR_OK;
    }

    // Accumulate data (handles TCP fragmentation, where body comes in another packet)
    int copy_len = p->tot_len;
    if (conn->request_len + copy_len > HTTP_MAX_REQUEST - 1) {
        copy_len = HTTP_MAX_REQUEST - 1 - conn->request_len;
    }
    
    if (copy_len > 0) {
        pbuf_copy_partial(p, conn->request_buf + conn->request_len, copy_len, 0);
        conn->request_len += copy_len;
        conn->request_buf[conn->request_len] = '\0';
    }

    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);

    // Check if we have complete request
    bool request_complete = false;
    const char* header_end = strstr(conn->request_buf, "\r\n\r\n");
    
    if (header_end) {
        if (strncmp(conn->request_buf, "GET ", 4) == 0 || strncmp(conn->request_buf, "OPTIONS ", 8) == 0) {
            request_complete = true;
        } else if (strncmp(conn->request_buf, "POST ", 5) == 0) {
            // For POST we must wait for complete body according to Content-Length
            const char* cl_str = strstr(conn->request_buf, "Content-Length:");
            int content_length = 0;
            if (cl_str && cl_str < header_end) {
                content_length = atoi(cl_str + 15);
            }
            int headers_len = (header_end + 4) - conn->request_buf;
            if (conn->request_len >= headers_len + content_length) {
                request_complete = true;
            }
        } else {
            // Unknown method, try to process what we have
            request_complete = true;
        }
    }

    if (request_complete) {
        // Ignore further incoming data after processing request
        tcp_recv(tpcb, nullptr);
        // Process request
        route_request(tpcb, conn, conn->request_buf, conn->request_len);
    }

    return ERR_OK;
}

/**
 * @brief TCP accept callback — called on new connection.
 */
static err_t http_accept_callback(void* arg, struct tcp_pcb* newpcb, err_t err) {
    HttpConnection* conn = conn_alloc();
    if (!conn) {
        // Pool full — reject connection
        tcp_close(newpcb);
        return ERR_MEM;
    }

    tcp_arg(newpcb, conn);
    tcp_recv(newpcb, http_recv_callback);
    tcp_sent(newpcb, http_sent_callback);
    tcp_err(newpcb, http_err_callback);
    tcp_poll(newpcb, http_poll_callback, 4); // Poll interval: ~2 s (4 × 500 ms)

    return ERR_OK;
}

// ============================================================================
// --- HTTP SERVER API — IMPLEMENTATION ---
// ============================================================================

bool http_server_start(uint16_t port) {
    // Clear connection pool
    memset(g_connections, 0, sizeof(g_connections));

    g_http_pcb = tcp_new();
    if (!g_http_pcb) {
        printf("[HTTP] ERROR: Cannot create TCP PCB!\n");
        return false;
    }

    err_t err = tcp_bind(g_http_pcb, IP_ANY_TYPE, port);
    if (err != ERR_OK) {
        printf("[HTTP] ERROR: Cannot bind to port %d (err=%d)\n", port, err);
        tcp_close(g_http_pcb);
        g_http_pcb = nullptr;
        return false;
    }

    g_http_pcb = tcp_listen(g_http_pcb);
    tcp_accept(g_http_pcb, http_accept_callback);
    g_http_running = true;

    printf("[HTTP] Server running on port %d\n", port);
    return true;
}

void http_server_stop() {
    if (g_http_pcb) {
        tcp_close(g_http_pcb);
        g_http_pcb = nullptr;
    }
    g_http_running = false;
    printf("[HTTP] Server stopped\n");
}

bool http_server_is_running() {
    return g_http_running;
}
